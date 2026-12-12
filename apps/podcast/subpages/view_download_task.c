#include "../podcast_store.h"
/**
 * @file view_download_task.c
 * @brief Download task page — stats card + header (select-all switch + selected count) + audio list + batch actions
 *
 * Mirrors the track-list pattern from view_album.c: a context struct manages the
 * checkbox array and selected count.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "view_download_task.h"
#include "../view.h"
#include "../app.h"
#include "../model.h"
#include "../controller.h"
#include "app_event.h"
#include "lv_page.h"
#include "lv_bottom_sheet.h"
#include "lang.h"

extern PodcastApp g_podcast_app;

/* ---- Page context ---- */
#define DL_PER_PAGE 20
#define DL_ETA_REFRESH_MS 3000   /* "ETA" refresh interval: recalculated every 3s */

/* Geometry of the task-row title scroll area. Row content width = 240 - 2*8
 * (page.container pad_all=8). */
#define DL_ROW_W       224   /* row content width (px) */
#define DL_TITLE_X      56   /* title-area left offset */
#define DL_STATUS_PAD    8   /* status-text right padding */
#define DL_STATUS_GAP    4   /* gap between title area and status text */
#define DL_TITLE_MIN_W  24   /* minimum title-area width */

typedef struct DownloadTaskPageCtx_s {
    struct PodcastApp* app;
    lv_obj_t** task_cbs;
    bool*     task_checked;
    int       task_count;
    DownloadTask *page_tasks;
    int page_cursor;
    bool page_previous;
    lv_obj_t* sel_label;
    lv_obj_t* action_bar;
    lv_obj_t* pause_btn;
    lv_obj_t* pause_label;
    lv_obj_t* delete_btn;
    lv_bottom_sheet_t* confirm_sheet;
    lv_obj_t* list_container;
    int       cur_page;
    int       total_pages;
    lv_obj_t* page_label;
    lv_obj_t* prev_btn;
    lv_obj_t* next_btn;
    /* Live progress refresh: status label + task id per visible row, for the
     * lv_timer to update "%d%%". */
    lv_obj_t* row_status_labels[DL_PER_PAGE];
    int       row_task_ids[DL_PER_PAGE];
    int       row_visible;
    lv_obj_t* eta_label;        /* stats-card "ETA" value label, refreshed by timer */
} DownloadTaskPageCtx;

static DownloadTaskPageCtx *s_active_dl_page = NULL;
static lv_timer_t *s_dl_refresh_timer = NULL;   /* singleton: 500ms refresh of download percentage */
static uint32_t s_dl_eta_tick = 0;              /* ETA refresh tick count (500ms per tick) */
static bool s_dl_evt_registered = false;        /* download-complete listener registered only once */

static void dl_prev_page(lv_event_t *e);
static void dl_next_page(lv_event_t *e);
static lv_obj_t* build_task_list(lv_obj_t* parent, DownloadTaskPageCtx* ctx);
static void calc_est_time(struct PodcastApp* app, char* buf, int buf_size);

/* ---- Download-complete event → refresh page via navigator ---- */

static void on_download_complete_event(app_event_t event, const void *data)
{
    (void)data;
    /* COMPLETED (success) and CHANGED (e.g. failure) both need a fresh stats
     * card + list, otherwise a failed task leaves the counts on a stale
     * "downloading" snapshot. */
    if (event != APP_EVENT_DOWNLOAD_COMPLETED &&
        event != APP_EVENT_DOWNLOAD_CHANGED) return;
    if (!s_active_dl_page) return;
    if (!s_active_dl_page->app) return;

    /* Full page rebuild via navigator — more robust than in-place list rebuild
     * because it recreates the screen, ensuring LVGL flex layout recalculates
     * correctly.  Don't push to back-stack (PAGE_DOWNLOAD_TASK is already the
     * current page), just navigate to it. */
    /* Validate the pointer still references a live screen before rebuilding.
     * (s_active_dl_page is only cleared at the start of the next page build,
     * never asynchronously, to avoid the lv_obj_delete_async race.) */
    if (!lv_obj_is_valid(s_active_dl_page->list_container)) return;

    PodcastApp *app = s_active_dl_page->app;
    page_navigator_navigate_to(&app->view->page_nav, app, PAGE_DOWNLOAD_TASK, NULL);
}

/* ---- Live refresh of download percentage ----
 * The download worker updates t->progress on CPU1 (8KB per chunk), while this
 * page writes "%" only once at build time, so a 500ms timer refreshes the
 * DOWNLOADING rows' percentage to the latest value. Singleton timer that
 * switches to the new s_active_dl_page on page rebuild; after page exit it
 * short-circuits via lv_obj_is_valid. */
static void dl_refresh_progress_cb(lv_timer_t* t) {
    (void)t;
    DownloadTaskPageCtx* ctx = s_active_dl_page;
    if (!ctx || !ctx->app || !ctx->app->model) return;
    if (!lv_obj_is_valid(ctx->list_container)) return;
    PodcastModel* m = ctx->app->model;

    for (int r = 0; r < ctx->row_visible && r < DL_PER_PAGE; r++) {
        lv_obj_t* lbl = ctx->row_status_labels[r];
        if (!lbl || !lv_obj_is_valid(lbl)) continue;
        int id = ctx->row_task_ids[r];
        /* Find the task by id, refresh only DOWNLOADING rows' "%" (other status text unchanged) */
        for (int i = 0; i < m->download_task_count; i++) {
            if (m->download_tasks[i].id == id &&
                m->download_tasks[i].status == DOWNLOAD_STATUS_DOWNLOADING) {
                if (m->download_tasks[i].finalizing)
                    lv_label_set_text(lbl, tr(STR_FINALIZING));
                else
                    lv_label_set_text_fmt(lbl, "%d%%", m->download_tasks[i].progress);
                break;
            }
        }
    }

    /* Refresh the "ETA" every DL_ETA_REFRESH_MS: remaining bytes / measured throughput */
    if (++s_dl_eta_tick >= (DL_ETA_REFRESH_MS / 500)) {
        s_dl_eta_tick = 0;
        if (ctx->eta_label && lv_obj_is_valid(ctx->eta_label)) {
            char est_buf[32];
            calc_est_time(ctx->app, est_buf, sizeof(est_buf));
            lv_label_set_text(ctx->eta_label, est_buf);
        }
    }
}

static void on_confirm_sheet_delete(lv_event_t* e) {
    DownloadTaskPageCtx* ctx = lv_event_get_user_data(e);
    /* The overlay is a child of the page screen, so during screen teardown this
     * fires AFTER on_dl_page_delete has already freed ctx (LVGL deletes parents
     * before children). Guard with s_active_dl_page == ctx so we only null the
     * pointer for a sheet whose page is still live (backdrop-click / cancel /
     * confirm), never writing to freed memory. */
    if (ctx && s_active_dl_page == ctx) ctx->confirm_sheet = NULL;
}

/* Free the page ctx + checkbox arrays when the screen is deleted.  The screen
 * is always async-deleted on navigation (rebuild and pop alike), so this runs
 * exactly once per page exit.  s_active_dl_page is cleared only when it still
 * points at *this* ctx — on a rebuild the singleton has already been repointed
 * to the new page, and clearing it here would clobber the live page. */
static void on_dl_page_delete(lv_event_t* e) {
    DownloadTaskPageCtx* ctx = lv_event_get_user_data(e);
    if (!ctx) return;
    if (s_active_dl_page == ctx) s_active_dl_page = NULL;
    free(ctx->task_checked);
    free(ctx->task_cbs);
    free(ctx->page_tasks);
    free(ctx);
}

static void on_sheet_cancel(lv_event_t* e) {
    DownloadTaskPageCtx* ctx = lv_event_get_user_data(e);
    if (ctx && ctx->confirm_sheet) {
        lv_bottom_sheet_close(ctx->confirm_sheet);
        ctx->confirm_sheet = NULL;
    }
}

/* ---- Helper: estimate remaining time (from measured throughput) ----
 * ETA = remaining bytes / measured average throughput. The in-flight task uses
 * its exact remaining bytes; queued tasks estimate size as duration x measured
 * "bytes per audio second". Falls back to conservative defaults before the
 * first sample arrives. */
static void calc_est_time(struct PodcastApp* app, char* buf, int buf_size) {
    int avg_bps = podcast_dl_avg_speed_bps();
    if (avg_bps <= 0) avg_bps = 200 * 1024;         /* ~200 KB/s assumed WiFi throughput */

    int bps_audio = podcast_dl_bytes_per_audio_sec();
    if (bps_audio <= 0) bps_audio = 16 * 1024;      /* ~128 kbps fallback bitrate */

    int active_id = podcast_dl_current_task_id();

    int64_t remaining_bytes = 0;
    int task_count = 0;
    for (int i = 0; i < app->model->download_task_count; i++) {
        const DownloadTask* t = &app->model->download_tasks[i];
        if (t->status == DOWNLOAD_STATUS_DOWNLOADING && t->id == active_id) {
            int rem = podcast_dl_current_remaining_bytes();
            /* Server gave Content-Length → exact remaining; otherwise estimate by remaining-duration ratio */
            remaining_bytes += rem > 0
                ? rem
                : (int64_t)t->duration_sec * (100 - t->progress) / 100 * bps_audio;
            task_count++;
        } else if (t->status == DOWNLOAD_STATUS_DOWNLOADING) {
            remaining_bytes += (int64_t)t->duration_sec * (100 - t->progress) / 100 * bps_audio;
            task_count++;
        } else if (t->status == DOWNLOAD_STATUS_PENDING) {
            remaining_bytes += (int64_t)t->duration_sec * bps_audio;
            task_count++;
        }
    }
    if (task_count == 0) {
        snprintf(buf, buf_size, "--");
        return;
    }

    int est_sec = (int)(remaining_bytes / avg_bps);
    if (est_sec < 60) {
        snprintf(buf, buf_size, tr(STR_SEC), est_sec);
    } else {
        snprintf(buf, buf_size, tr(STR_MIN_EST), est_sec / 60);
    }
}

/* ---- Helper: count tasks by status ---- */
static void count_statuses(struct PodcastApp* app, int* pending, int* completed,
                           int* failed) {
    (void)app;
    podcast_job_counts_t counts = {0};
    podcast_store_job_counts(&counts);
    *pending = counts.pending; *completed = counts.completed; *failed = counts.failed;
}

/* ---- Select all / none ---- */
static void set_all_checked(DownloadTaskPageCtx* ctx, bool val) {
    for (int i = 0; i < ctx->task_count; i++) {
        ctx->task_checked[i] = val;
        if (ctx->task_cbs[i]) {
            if (val) lv_obj_add_state(ctx->task_cbs[i], LV_STATE_CHECKED);
            else     lv_obj_remove_state(ctx->task_cbs[i], LV_STATE_CHECKED);
        }
    }
}

/* ---- Update selected count & action-bar visibility ---- */
static void update_sel_label(DownloadTaskPageCtx* ctx) {
    int n = 0;
    for (int i = 0; i < ctx->task_count; i++)
        if (ctx->task_checked[i]) n++;

    /* Update selected-count label */
    if (ctx->sel_label) {
        lv_label_set_text_fmt(ctx->sel_label, "%d", n);
    }

    /* Delete applies to any selected item (completed→drop record keep file;
     * downloading→cancel and delete partial), so show the bar whenever anything
     * is selected. */
    if (n > 0) {
        lv_obj_clear_flag(ctx->action_bar, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(ctx->action_bar, LV_OBJ_FLAG_HIDDEN);
    }
}

/* ---- Select-all switch callback ---- */
static void on_select_all_switch(lv_event_t* e) {
    DownloadTaskPageCtx* ctx = lv_event_get_user_data(e);
    lv_obj_t* sw = lv_event_get_current_target_obj(e);
    set_all_checked(ctx, lv_obj_has_state(sw, LV_STATE_CHECKED));
    update_sel_label(ctx);
}

/* ---- Checkbox change callback ---- */
static void on_checkbox_changed(lv_event_t* e) {
    lv_obj_t* cb = lv_event_get_current_target_obj(e);
    int idx = (int)(uintptr_t)lv_obj_get_user_data(cb);
    DownloadTaskPageCtx* ctx = lv_event_get_user_data(e);
    ctx->task_checked[idx] = lv_obj_has_state(cb, LV_STATE_CHECKED);
    update_sel_label(ctx);
}

/* ---- Delete-confirm callback ----
 * Completed → drop record, keep audio file; downloading/pending → cancel and
 * delete the partial file. */
static void on_delete_confirm(lv_event_t* e) {
    DownloadTaskPageCtx* ctx = lv_event_get_user_data(e);
    if (ctx && ctx->confirm_sheet) {
        lv_bottom_sheet_close(ctx->confirm_sheet);
        ctx->confirm_sheet = NULL;
    }
    if (!ctx) return;
    int total = ctx->task_count;
    if (total <= 0) return;
    int* keep_file_ids = (int*)malloc(sizeof(int) * total);  /* drop record, keep file */
    int* purge_ids     = (int*)malloc(sizeof(int) * total);  /* cancel, delete partial */
    if (!keep_file_ids || !purge_ids) { free(keep_file_ids); free(purge_ids); return; }
    int nk = 0, np = 0;
    for (int i = 0; i < total; i++) {
        if (!ctx->task_checked[i]) continue;
        download_status_t s = ctx->page_tasks[i].status;
        int id = ctx->page_tasks[i].id;
        if (s == DOWNLOAD_STATUS_PENDING || s == DOWNLOAD_STATUS_DOWNLOADING)
            purge_ids[np++] = id;
        else
            keep_file_ids[nk++] = id;   /* COMPLETED / FAILED: remove record only */
    }
    /* Cancel downloading/pending first (abort transfer, delete partial), then
     * remove completed records (keep audio). Both clear the persisted JSON and
     * the in-RAM record, matched by id, independently. */
    if (np > 0) podcast_controller_cancel_download_tasks(ctx->app, purge_ids, np);
    if (nk > 0) podcast_controller_delete_download_records(ctx->app, keep_file_ids, nk);
    if (np > 0 || nk > 0)
        page_navigator_navigate_to(&ctx->app->view->page_nav, ctx->app, PAGE_DOWNLOAD_TASK, NULL);
    free(keep_file_ids);
    free(purge_ids);
}

/* ---- Pause / Resume button ---- */
static void on_pause_resume_clicked(lv_event_t* e) {
    DownloadTaskPageCtx* ctx = lv_event_get_user_data(e);
    struct PodcastApp *app = ctx ? ctx->app : NULL;
    if (!app) return;
    if (podcast_controller_is_download_paused(app)) {
        podcast_controller_resume_all_downloads(app);
    } else {
        podcast_controller_pause_all_downloads(app);
    }
    /* Refresh the page to update button text */
    if (ctx && ctx->app) {
        page_navigator_navigate_to(&ctx->app->view->page_nav, ctx->app,
                                   PAGE_DOWNLOAD_TASK, NULL);
    }
}

/* ---- Delete button: pop up confirmation ---- */
static void on_delete_clicked(lv_event_t* e) {
    DownloadTaskPageCtx* ctx = lv_event_get_user_data(e);
    lv_obj_t* scr = lv_screen_active();
    ctx->confirm_sheet = lv_bottom_sheet_create(scr);
    lv_obj_add_event_cb(ctx->confirm_sheet->overlay, on_confirm_sheet_delete, LV_EVENT_DELETE, ctx);

    lv_obj_t* content = lv_bottom_sheet_get_content(ctx->confirm_sheet);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(content, 16, 0);

    lv_obj_t* msg = lv_label_create(content);
    lv_label_set_text(msg, tr(STR_DELETE_SELECTED_TASKS));
    lv_obj_set_style_text_color(msg, lv_color_hex(0x666666), 0);

    lv_obj_t* confirm = lv_button_create(content);
    lv_obj_set_size(confirm, LV_PCT(100), 44);
    lv_obj_set_style_bg_color(confirm, lv_color_hex(0xE53935), 0);
    lv_obj_set_style_radius(confirm, 6, 0);
    lv_obj_add_event_cb(confirm, on_delete_confirm, LV_EVENT_CLICKED, ctx);
    lv_obj_t* cfl = lv_label_create(confirm);
    lv_label_set_text(cfl, tr(STR_DELETE));
    lv_obj_center(cfl);
    lv_obj_set_style_text_color(cfl, lv_color_hex(0xFFFFFF), 0);

    lv_obj_t* cancel = lv_button_create(content);
    lv_obj_set_size(cancel, LV_PCT(100), 44);
    lv_obj_set_style_bg_color(cancel, lv_color_hex(0xCCCCCC), 0);
    lv_obj_set_style_radius(cancel, 6, 0);
    lv_obj_add_event_cb(cancel, on_sheet_cancel, LV_EVENT_CLICKED, ctx);
    lv_obj_t* cl = lv_label_create(cancel);
    lv_label_set_text(cl, tr(STR_CANCEL));
    lv_obj_center(cl);
}

/* ---- Build stats card ---- */
static lv_obj_t* build_stats_card(lv_obj_t* parent, struct PodcastApp* app, DownloadTaskPageCtx* ctx) {
    lv_obj_t* card = lv_obj_create(parent);
    lv_obj_set_size(card, LV_PCT(100), 64);
    lv_obj_set_style_bg_color(card, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_border_width(card, 0, 0);
    lv_obj_set_style_radius(card, 8, 0);
    lv_obj_set_style_pad_all(card, 4, 0);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(card, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    int pending, completed, failed;
    count_statuses(app, &pending, &completed, &failed);

    char est_buf[32];
    calc_est_time(app, est_buf, sizeof(est_buf));

    char pend_buf[8], comp_buf[8], fail_buf[8];
    snprintf(pend_buf, sizeof(pend_buf), "%d", pending);
    snprintf(comp_buf, sizeof(comp_buf), "%d", completed);
    snprintf(fail_buf, sizeof(fail_buf), "%d", failed);

    const char* vals[]   = {pend_buf, comp_buf, fail_buf, est_buf};
    const char* labels[] = {tr(STR_PENDING), tr(STR_DONE), tr(STR_FAILED), tr(STR_ETA)};

    for (int i = 0; i < 4; i++) {
        lv_obj_t* item = lv_obj_create(card);
        lv_obj_set_flex_flow(item, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(item, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_border_width(item, 0, 0);
        lv_obj_set_style_bg_opa(item, LV_OPA_TRANSP, 0);
        lv_obj_set_style_pad_all(item, 0, 0);
        lv_obj_set_size(item, LV_SIZE_CONTENT, LV_SIZE_CONTENT);

        lv_obj_t* v = lv_label_create(item);
        lv_label_set_text(v, vals[i]);
        lv_obj_set_style_text_font(v, g_cjk_font, 0);
        /* Failed count uses a red accent when non-zero to draw the eye. */
        lv_color_t vcolor = (i == 2 && failed > 0)
                          ? lv_color_hex(0xD32F2F) : lv_color_hex(0x1976D2);
        lv_obj_set_style_text_color(v, vcolor, 0);
        if (i == 3) ctx->eta_label = v;   /* remember the "ETA" label for timer refresh */

        lv_obj_t* l = lv_label_create(item);
        lv_label_set_text(l, labels[i]);
        lv_obj_set_style_text_font(l, g_cjk_font, 0);
        lv_obj_set_style_text_color(l, lv_color_hex(0x888888), 0);
    }
    return card;
}

/* ---- Build list header (select-all switch | ALL | Title | Status) ---- */
static lv_obj_t* build_list_header(lv_obj_t* parent, DownloadTaskPageCtx* ctx) {
    lv_obj_t* hdr = lv_obj_create(parent);
    lv_obj_set_size(hdr, LV_PCT(100), 28);
    lv_obj_set_style_border_width(hdr, 0, 0);
    lv_obj_set_style_bg_color(hdr, lv_color_hex(0xFAFAFA), 0);
    lv_obj_set_style_pad_all(hdr, 0, 0);

    /* Select-all switch */
    lv_obj_t* sw = lv_switch_create(hdr);
    lv_obj_set_size(sw, 40, 22);
    lv_obj_align(sw, LV_ALIGN_LEFT_MID, 4, 0);
    lv_obj_add_event_cb(sw, on_select_all_switch, LV_EVENT_VALUE_CHANGED, ctx);

    lv_obj_t* sw_label = lv_label_create(hdr);
    lv_label_set_text(sw_label, tr(STR_ALL));
    lv_obj_align(sw_label, LV_ALIGN_LEFT_MID, 48, 0);
    lv_obj_set_style_text_font(sw_label, g_cjk_font, 0);
    lv_obj_set_style_text_color(sw_label, lv_color_hex(0x666666), 0);

    /* Page nav: ◀ X/N ▶ */
    ctx->prev_btn = lv_button_create(hdr);
    lv_obj_set_size(ctx->prev_btn, 28, 22);
    lv_obj_align(ctx->prev_btn, LV_ALIGN_RIGHT_MID, -110, 0);
    lv_obj_set_style_pad_all(ctx->prev_btn, 0, 0);
    lv_obj_set_style_bg_opa(ctx->prev_btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_shadow_width(ctx->prev_btn, 0, 0);
    lv_obj_set_style_border_width(ctx->prev_btn, 0, 0);
    lv_obj_t* pt = lv_label_create(ctx->prev_btn);
    lv_label_set_text(pt, "<"); lv_obj_center(pt);
    lv_obj_set_style_text_color(pt, lv_color_hex(0x1976D2), 0);
    lv_obj_set_style_text_font(pt, g_cjk_font, 0);

    ctx->page_label = lv_label_create(hdr);
    lv_label_set_text(ctx->page_label, "1/1");
    lv_obj_align(ctx->page_label, LV_ALIGN_RIGHT_MID, -78, 0);
    lv_obj_set_style_text_color(ctx->page_label, lv_color_hex(0x666666), 0);
    lv_obj_set_style_text_font(ctx->page_label, g_cjk_font, 0);

    ctx->next_btn = lv_button_create(hdr);
    lv_obj_set_size(ctx->next_btn, 28, 22);
    lv_obj_align(ctx->next_btn, LV_ALIGN_RIGHT_MID, -48, 0);
    lv_obj_set_style_pad_all(ctx->next_btn, 0, 0);
    lv_obj_set_style_bg_opa(ctx->next_btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_shadow_width(ctx->next_btn, 0, 0);
    lv_obj_set_style_border_width(ctx->next_btn, 0, 0);
    lv_obj_t* nt = lv_label_create(ctx->next_btn);
    lv_label_set_text(nt, ">"); lv_obj_center(nt);
    lv_obj_set_style_text_color(nt, lv_color_hex(0x1976D2), 0);
    lv_obj_set_style_text_font(nt, g_cjk_font, 0);
    lv_obj_add_event_cb(ctx->prev_btn, dl_prev_page, LV_EVENT_CLICKED, ctx);
    lv_obj_add_event_cb(ctx->next_btn, dl_next_page, LV_EVENT_CLICKED, ctx);

    /* Status column header */
    lv_obj_t* sh = lv_label_create(hdr);
    lv_label_set_text(sh, tr(STR_STATUS));
    lv_obj_align(sh, LV_ALIGN_RIGHT_MID, -8, 0);
    lv_obj_set_style_text_color(sh, lv_color_hex(0xAAAAAA), 0);
    lv_obj_set_style_text_font(sh, g_cjk_font, 0);

    return hdr;
}

/* ---- Pagination ---- */

static void dl_prev_page(lv_event_t *e) {
    DownloadTaskPageCtx *ctx = lv_event_get_user_data(e);
    if (ctx && ctx->cur_page > 0) { ctx->page_cursor = ctx->task_count ? ctx->page_tasks[0].id : 0; ctx->page_previous = true; ctx->cur_page--; build_task_list(ctx->list_container, ctx); }
}
static void dl_next_page(lv_event_t *e) {
    DownloadTaskPageCtx *ctx = lv_event_get_user_data(e);
    if (ctx && ctx->cur_page < ctx->total_pages - 1) { ctx->page_cursor = ctx->task_count ? ctx->page_tasks[ctx->task_count-1].id : 0; ctx->page_previous = false; ctx->cur_page++; build_task_list(ctx->list_container, ctx); }
}

/* ---- Build a single download-task row ---- */
static lv_obj_t* build_task_row(lv_obj_t* parent, const DownloadTask* task, int index,
                                 int row_idx, DownloadTaskPageCtx* ctx) {
    lv_obj_t* row = lv_obj_create(parent);
    lv_obj_set_size(row, LV_PCT(100), 32);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_bg_color(row, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_pad_all(row, 0, 0);

    /* checkbox */
    lv_obj_t* cb = lv_checkbox_create(row);
    lv_obj_set_width(cb, 24);
    lv_obj_align(cb, LV_ALIGN_LEFT_MID, 4, 0);
    lv_obj_set_style_pad_all(cb, 0, 0);
    lv_obj_set_user_data(cb, (void*)(uintptr_t)index);
    lv_obj_add_event_cb(cb, on_checkbox_changed, LV_EVENT_VALUE_CHANGED, ctx);
    ctx->task_cbs[index] = cb;

    /* Index */
    char num_buf[12];
    snprintf(num_buf, sizeof(num_buf), "%02d", index + 1);
    lv_obj_t* num = lv_label_create(row);
    lv_label_set_text(num, num_buf);
    lv_obj_align(num, LV_ALIGN_LEFT_MID, 32, 0);
    lv_obj_set_style_text_color(num, lv_color_hex(0x999999), 0);

    /* Status area (right-aligned) — determine the status text first; the title width shrinks accordingly */
    uint32_t status_color;
    const char* status_text;
    char pct_buf[12];
    switch (task->status) {
        case DOWNLOAD_STATUS_PENDING:
            status_color = 0x888888; status_text = tr(STR_PENDING); break;
        case DOWNLOAD_STATUS_DOWNLOADING:
            status_color = 0x1976D2;
            if (task->finalizing) {
                status_text = tr(STR_FINALIZING);
            } else {
                snprintf(pct_buf, sizeof(pct_buf), "%d%%", task->progress);
                status_text = pct_buf;
            }
            break;
        case DOWNLOAD_STATUS_COMPLETED:
            status_color = 0x4CAF50; status_text = tr(STR_DONE); break;
        case DOWNLOAD_STATUS_FAILED:
            status_color = 0xE53935; status_text = tr(STR_FAILED); break;
        default:
            status_color = 0x888888; status_text = "?"; break;
    }

    lv_obj_t* st = lv_label_create(row);
    lv_label_set_text(st, status_text);
    lv_obj_align(st, LV_ALIGN_RIGHT_MID, -DL_STATUS_PAD, 0);
    lv_obj_set_style_text_color(st, lv_color_hex(status_color), 0);
    lv_obj_set_style_text_font(st, g_cjk_font, 0);

    /* Record status label + task id for the 500ms timer to refresh DOWNLOADING rows' "%" */
    if (row_idx >= 0 && row_idx < DL_PER_PAGE) {
        ctx->row_status_labels[row_idx] = st;
        ctx->row_task_ids[row_idx]     = task->id;
    }

    /* Title (track name) — placed in a fixed-width clipped scroll area so long
     * titles scroll horizontally without overlapping the status/percentage.
     * Reserved status width = max(current status text, "100%"): the percentage
     * grows from 1 to 3 digits, the right-aligned label expands leftward, and
     * reserving only the current text (e.g. "0%") would overlap the title. */
    lv_point_t tsz, ssz, psz;
    lv_text_get_size(&tsz, task->episode_title, g_cjk_font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_text_get_size(&ssz, status_text, g_cjk_font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_text_get_size(&psz, "100%", g_cjk_font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    int32_t status_w = ssz.x > psz.x ? ssz.x : psz.x;
    int32_t title_w = DL_ROW_W - DL_TITLE_X - DL_STATUS_PAD - DL_STATUS_GAP - status_w;
    if (title_w < DL_TITLE_MIN_W) title_w = DL_TITLE_MIN_W;

    lv_obj_t* title_box = lv_obj_create(row);
    lv_obj_set_size(title_box, title_w, 32);
    lv_obj_align(title_box, LV_ALIGN_LEFT_MID, DL_TITLE_X, 0);
    lv_obj_set_style_pad_all(title_box, 0, 0);
    lv_obj_set_style_border_width(title_box, 0, 0);
    lv_obj_set_style_bg_opa(title_box, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(title_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(title_box, LV_OBJ_FLAG_OVERFLOW_VISIBLE);  /* clip overflowing title text */

    lv_obj_t* title = lv_label_create(title_box);
    lv_label_set_text(title, task->episode_title);
    lv_obj_set_style_text_font(title, g_cjk_font, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0x333333), 0);
    lv_obj_align(title, LV_ALIGN_LEFT_MID, 0, 0);

    /* Title too long → scroll to the end to reveal the full title, pause 2s, then loop back to the start */
    if (tsz.x > title_w) {
        int32_t scroll_end = title_w - tsz.x;       /* negative: scroll left */
        uint32_t dur = (uint32_t)(-scroll_end) * 12; /* ~12 ms/px */
        if (dur < 800) dur = 800;

        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, title);
        lv_anim_set_exec_cb(&a, (lv_anim_exec_xcb_t)lv_obj_set_x);
        lv_anim_set_values(&a, 0, scroll_end);
        lv_anim_set_duration(&a, dur);
        lv_anim_set_repeat_delay(&a, 2000);
        lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
        lv_anim_start(&a);
    }

    /* Bottom divider */
    lv_obj_t* line = lv_obj_create(row);
    lv_obj_set_size(line, LV_PCT(100), 1);
    lv_obj_align(line, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_color(line, lv_color_hex(0xEEEEEE), 0);
    lv_obj_set_style_border_width(line, 0, 0);

    return row;
}

/* ---- Build the audio list ---- */
static lv_obj_t* build_task_list(lv_obj_t* parent, DownloadTaskPageCtx* ctx) {
    lv_obj_clean(parent);
    ctx->list_container = parent;
    ctx->row_visible = 0;

    if (!ctx->page_tasks) ctx->page_tasks = calloc(DL_PER_PAGE, sizeof(*ctx->page_tasks));
    if (!ctx->page_tasks) return parent;
    podcast_job_counts_t totals = {0};
    if (!podcast_store_job_page(ctx->page_cursor, ctx->page_previous, ctx->page_tasks, &ctx->task_count, &totals)) return parent;
    ctx->total_pages = (totals.total + DL_PER_PAGE - 1) / DL_PER_PAGE;
    if (ctx->total_pages < 1) ctx->total_pages = 1;
    free(ctx->task_checked); free(ctx->task_cbs);
    ctx->task_checked = calloc(DL_PER_PAGE, sizeof(bool));
    ctx->task_cbs = calloc(DL_PER_PAGE, sizeof(lv_obj_t *));
    if (!ctx->task_checked || !ctx->task_cbs) return parent;
    ctx->row_visible = ctx->task_count;
    for (int i = 0; i < ctx->task_count; ++i) build_task_row(parent, &ctx->page_tasks[i], i, i, ctx);
    if (!ctx->task_count) {
        lv_obj_t *empty = lv_label_create(parent);
        lv_label_set_text(empty, tr(STR_NO_DOWNLOAD_TASKS));
    }

    /* Update page label */
    if (ctx->page_label)
        lv_label_set_text_fmt(ctx->page_label, "%d/%d", ctx->cur_page + 1, ctx->total_pages);

    /* Enable/disable prev/next via text color (buttons are transparent) */
    if (ctx->prev_btn) {
        lv_obj_t *pl = lv_obj_get_child(ctx->prev_btn, 0);
        lv_obj_set_style_text_color(pl,
            ctx->cur_page > 0 ? lv_color_hex(0x1976D2) : lv_color_hex(0xCCCCCC), 0);
    }
    if (ctx->next_btn) {
        lv_obj_t *nl = lv_obj_get_child(ctx->next_btn, 0);
        lv_obj_set_style_text_color(nl,
            ctx->cur_page < ctx->total_pages - 1 ? lv_color_hex(0x1976D2) : lv_color_hex(0xCCCCCC), 0);
    }

    /* Reset selection */
    if (ctx->sel_label) lv_label_set_text(ctx->sel_label, "0");
    if (ctx->action_bar) lv_obj_add_flag(ctx->action_bar, LV_OBJ_FLAG_HIDDEN);

    return parent;
}

/* ---- Build bottom action bar (selected count | spacer | Delete) ----
 * Matches view_channel.c's bar4: attached to page.screen as a FLOATING layer,
 * bottom-aligned, floating above the list so the flex layout can't push it off
 * screen and clip it. */
static lv_obj_t* build_action_bar(lv_obj_t* parent, DownloadTaskPageCtx* ctx) {
    lv_obj_t* bar = lv_obj_create(parent);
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

    /* Selected count */
    ctx->sel_label = lv_label_create(bar);
    lv_obj_set_width(ctx->sel_label, 30);
    lv_label_set_text(ctx->sel_label, "0");
    lv_obj_set_style_text_align(ctx->sel_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(ctx->sel_label, lv_color_hex(0x1976D2), 0);

    /* Flexible spacer */
    lv_obj_t* sp = lv_obj_create(bar);
    lv_obj_remove_style_all(sp);
    lv_obj_set_flex_grow(sp, 1);

    /* Delete button: completed→drop record keep file; downloading/pending→cancel and delete partial */
    ctx->delete_btn = lv_button_create(bar);
    lv_obj_set_size(ctx->delete_btn, 80, 28);
    lv_obj_set_style_bg_color(ctx->delete_btn, lv_color_hex(0xE53935), 0);
    lv_obj_set_style_radius(ctx->delete_btn, 6, 0);
    lv_obj_add_event_cb(ctx->delete_btn, on_delete_clicked, LV_EVENT_CLICKED, ctx);
    lv_obj_t* dl = lv_label_create(ctx->delete_btn);
    lv_label_set_text(dl, tr(STR_DELETE));
    lv_obj_center(dl);
    lv_obj_set_style_text_color(dl, lv_color_hex(0xFFFFFF), 0);

    /* Pause / Resume button — to the right of Delete */
    ctx->pause_btn = lv_button_create(bar);
    lv_obj_set_size(ctx->pause_btn, 80, 28);
    lv_obj_set_style_bg_color(ctx->pause_btn,
        podcast_controller_is_download_paused(ctx->app)
            ? lv_color_hex(0x4CAF50) : lv_color_hex(0xFF9800), 0);
    lv_obj_set_style_radius(ctx->pause_btn, 6, 0);
    lv_obj_add_event_cb(ctx->pause_btn, on_pause_resume_clicked, LV_EVENT_CLICKED, ctx);
    ctx->pause_label = lv_label_create(ctx->pause_btn);
    lv_label_set_text(ctx->pause_label,
        podcast_controller_is_download_paused(ctx->app) ? tr(STR_RESUME) : tr(STR_PAUSE));
    lv_obj_center(ctx->pause_label);
    lv_obj_set_style_text_color(ctx->pause_label, lv_color_hex(0xFFFFFF), 0);

    ctx->action_bar = bar;
    return bar;
}

/* ---- Main page build function ---- */
static lv_obj_t* build_download_task_page(struct PodcastApp* app, void* user_data) {
    (void)user_data;
    Page page = lv_page_create(tr(STR_DOWNLOAD_TASK), true, page_navigator_navigate_back, &app->view->page_nav);

    if (!s_dl_evt_registered) {
        app_event_register(on_download_complete_event);
        s_dl_evt_registered = true;
        printf("[dl_task] registered download-complete listener\n"); fflush(stdout);
    }

    /* Invalidate old page pointer BEFORE building the new one.
     * Using an LV_EVENT_DELETE callback races with lv_obj_delete_async:
     * the old screen's async delete can clear s_active_dl_page AFTER the
     * new page has already set it.  Clearing it here is synchronous and safe. */
    s_active_dl_page = NULL;

    lv_obj_set_style_bg_color(page.container, lv_color_hex(0xF5F5F5), 0);
    lv_obj_set_style_pad_all(page.container, 8, 0);
    lv_obj_set_style_pad_row(page.container, 6, 0);
    /* Whole page is fixed (non-scrolling): only the audio list below (list_container) scrolls vertically */
    lv_obj_set_scroll_dir(page.container, LV_DIR_NONE);
    lv_obj_set_scroll_dir(page.screen, LV_DIR_NONE);

    /* Context */
    DownloadTaskPageCtx* ctx = malloc(sizeof(DownloadTaskPageCtx));
    if (!ctx) { lv_obj_delete(page.screen); return NULL; }
    memset(ctx, 0, sizeof(DownloadTaskPageCtx));
    ctx->app = app;
    /* ctx's lifetime is tied to the screen: on_dl_page_delete frees ctx and the
     * checkbox arrays exactly once when the screen is async-deleted. */
    lv_obj_add_event_cb(page.screen, on_dl_page_delete, LV_EVENT_DELETE, ctx);

    /* Stats card */
    build_stats_card(page.container, app, ctx);

    /* Header (select-all switch | ALL | Title | Status) */
    build_list_header(page.container, ctx);

    /* Audio list — fixed height (container height − stats card 64 − header 28 −
     * padding 16 − row gap 12). Not flex_grow: in this project's LVGL build
     * flex-grow has no effect on height, so the list would size to its content
     * (20 rows × 32px = 640px per page), overflow the container, and scroll the
     * whole page. */
    int list_h = lv_display_get_vertical_resolution(lv_display_get_default())
                 - LV_STATUS_BAR_HEIGHT      /* 24 status-bar spacer */
                 - LV_PAGE_HEADER_HEIGHT     /* 28 page header */
                 - 64                        /* stats card */
                 - 28                        /* header */
                 - 16                        /* container pad_all 8×2 */
                 - 12;                       /* container pad_row 6×2 */
    if (list_h < 40) list_h = 40;
    lv_obj_t* list_container = lv_obj_create(page.container);
    lv_obj_set_size(list_container, LV_PCT(100), list_h);
    lv_obj_set_style_border_width(list_container, 0, 0);
    lv_obj_set_style_bg_color(list_container, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_pad_all(list_container, 0, 0);
    /* Reserve bottom height for the action bar: once checked, the bar floats
     * over the list (bottom-anchored); without this padding the last row is
     * covered when scrolled to the bottom. 44px covers the 40px bar + shadow. */
    lv_obj_set_style_pad_bottom(list_container, 44, 0);
    lv_obj_set_flex_flow(list_container, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(list_container, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list_container, LV_SCROLLBAR_MODE_AUTO);
    build_task_list(list_container, ctx);

    /* Action bar — floating bottom-anchored layer, attached to page.screen
     * (not the flex container), floating above the list so the buttons are not
     * pushed off screen and clipped by the flex layout.
     * (Must be created after the list so ctx->action_bar is valid.) */
    build_action_bar(page.screen, ctx);

    /* 500ms timer live-refreshes download percentage (singleton, switches to the new ctx on page rebuild) */
    if (!s_dl_refresh_timer)
        s_dl_refresh_timer = lv_timer_create(dl_refresh_progress_cb, 500, NULL);

    s_active_dl_page = ctx;

    printf("[INF] Download Task page built (%d tasks)\n", ctx->task_count);
    fflush(stdout);
    return page.screen;
}

void podcast_view_download_task_init_registry(struct PodcastApp* app) {
    PAGE_REGISTE(app, PAGE_DOWNLOAD_TASK, build_download_task_page);
}

/* Tear down the singleton refresh timer and the once-registered listener when
 * the app stops.  Without this the 500ms timer and the download-complete
 * listener survive the app (they're not tied to a page LV_EVENT_DELETE), so on
 * the next session the timer would keep ticking against a stale s_active_dl_page.
 * Called synchronously from podcast_view_deinit — NOT via LV_EVENT_DELETE, which
 * races with lv_obj_delete_async on navigation. */
void podcast_view_download_task_deinit(void) {
    if (s_dl_refresh_timer) {
        lv_timer_del(s_dl_refresh_timer);
        s_dl_refresh_timer = NULL;
    }
    if (s_dl_evt_registered) {
        app_event_unregister(on_download_complete_event);
        s_dl_evt_registered = false;
    }
    s_active_dl_page = NULL;
}
