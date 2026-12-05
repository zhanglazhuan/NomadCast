#include "../playback_store.h"
/**
 * @file view_player.c
 * @brief 播放页 — 封面 + 进度条 + 控制按钮 + 定时关机弹窗
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "view_player.h"
#include "view_tab_bar.h"
#include "../view.h"
#include "../app.h"
#include "../model.h"
#include "../controller.h"
#include "../hal.h"
#include "../cache.h"
#include "../library_store.h"
#include "lv_bottom_sheet.h"
#include "lv_num_input.h"
#include "lv_page.h"
#include "lang.h"

extern PodcastApp g_podcast_app;

static void fmt_time(int sec, char* buf, int sz);

/* ── Player position polling ───────────────────────────────────────────── */

typedef struct {
    lv_obj_t   *pbar;
    lv_obj_t   *time_label;
    lv_obj_t   *total_label;    /* right-aligned "1:05" — refreshed once the real duration is known */
    lv_obj_t   *pp_label;       /* play/pause button glyph — synced to model state */
    int         duration;
    podcast_key_t episode_id;
    podcast_key_t channel_id;
    int         last_saved;     /* debounce: last saved position */
    bool        dragging;       /* user is dragging the seek slider */
    lv_timer_t *pos_timer;
} PlayerCtx;

static void player_pos_timer_cb(lv_timer_t *timer) {
    PlayerCtx *ctx = (PlayerCtx *)lv_timer_get_user_data(timer);
    if (!ctx) return;

    if(podcast_model_is_playing(&g_podcast_app)&&!hal_audio_is_playing())
        podcast_model_set_playing(&g_podcast_app,false);

    /* Keep the play/pause glyph in sync with playback state, which may be
     * toggled by the physical key from another thread. */
    if (ctx->pp_label && lv_obj_is_valid(ctx->pp_label)) {
        lv_label_set_text(ctx->pp_label,
            podcast_model_is_playing(&g_podcast_app) ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
    }

    if (!podcast_model_is_playing(&g_podcast_app)) return;

    int pos = hal_audio_get_position_sec();

    /* The feed's itunes:duration can be wrong (e.g. a 1:05 teaser vs. the real
     * hour-long episode).  Once the decoder has reported the true stream
     * duration, adopt it so the bar/total label stop ending early while audio
     * keeps playing. */
    int real_dur = hal_audio_get_duration_sec();
    if (real_dur > 0 && real_dur != ctx->duration) {
        ctx->duration = real_dur;
        if (lv_obj_is_valid(ctx->pbar))
            lv_slider_set_range(ctx->pbar, 0, real_dur > 0 ? real_dur : 1);
        if (lv_obj_is_valid(ctx->total_label)) {
            char db[16]; fmt_time(real_dur, db, sizeof(db));
            lv_label_set_text(ctx->total_label, db);
        }
        /* Option 1: write the real duration back so the episode lists stop
         * showing the wrong feed itunes:duration.  Update both the transient
         * network stores and (for a downloaded episode) the persisted bucket.
         * (Episode flow only — raw-path has !podcast_key_valid(episode_id).) */
        if (podcast_key_valid(ctx->episode_id)) {
            podcast_model_update_episode_duration(&g_podcast_app, ctx->episode_id, real_dur);
            library_update_duration(&g_podcast_app, ctx->episode_id, real_dur);
        }
    }

    if (pos > ctx->duration && ctx->duration > 0) pos = ctx->duration;

    if (lv_obj_is_valid(ctx->pbar) && !ctx->dragging)
        lv_slider_set_value(ctx->pbar, pos, LV_ANIM_OFF);

    /* While the user drags the knob, the left time label is driven by the
     * slider's VALUE_CHANGED handler (showing the drag target), not by the
     * live position — otherwise it keeps ticking during the drag. */
    if (!ctx->dragging) {
        char buf[16];
        snprintf(buf, sizeof(buf), "%d:%02d", pos / 60, pos % 60);
        if (lv_obj_is_valid(ctx->time_label))
            lv_label_set_text(ctx->time_label, buf);
    }

    /* Periodic save: every 5 seconds (episode flow only — raw-path resume
     * position is tracked separately by the audio_player play_history). */
    if (podcast_key_valid(ctx->episode_id) &&
        pos > 0 && (pos - ctx->last_saved >= 15 || pos < ctx->last_saved)) {
        ctx->last_saved = pos;
        playback_set_position(ctx->episode_id, ctx->channel_id,
                                    pos, ctx->duration);
    }
}

static void player_ctx_cleanup(lv_event_t *e) {
    PlayerCtx *ctx = (PlayerCtx *)lv_event_get_user_data(e);
    if (!ctx) return;
    /* Final save on page close */
    if (podcast_key_valid(ctx->episode_id)) {
        int pos = hal_audio_get_position_sec();
        if (pos > 0)
            playback_set_position(ctx->episode_id, ctx->channel_id,
                                        pos, ctx->duration);
    }
    if (ctx->pos_timer) { lv_timer_del(ctx->pos_timer); ctx->pos_timer = NULL; }
    free(ctx);
}

/* ── Seek slider (drag → release) ───────────────────────────────────────── */
/* While dragging, only the label follows the knob; the audio keeps playing.  On
 * release the target second is handed to audio_player_seek_to_sec, which no-ops
 * for network streams / MP4 and rebuilds+seeks for local ADTS/MP3. */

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
    /* ctx->duration is the real length (local-library cache / feed); pass it so
     * the seek can fall back to a linear byte estimate even when the decoder
     * has not reported a duration for ADTS (no in-band duration). */
    hal_audio_seek_to_sec(target, ctx->duration);
}

/* ── Play/pause ────────────────────────────────────────────────────────── */

static void on_play_pause(lv_event_t* e) {
    lv_obj_t *label = lv_event_get_user_data(e);
    podcast_controller_toggle_play_pause(&g_podcast_app);
    if (label && lv_obj_is_valid(label)) {
        lv_label_set_text(label,
            podcast_model_is_playing(&g_podcast_app) ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
    }
}
static void on_prev(lv_event_t* e) { (void)e; }
static void on_next(lv_event_t* e) { (void)e; }
/* ── 播放列表弹窗上下文 ──────────────────────────────────────────────────── */

typedef struct {
    lv_obj_t* overlay;         // bottom sheet overlay (用于关闭)
    lv_obj_t* sel_label;       // 底部操作栏选中计数
    lv_obj_t** track_cbs;     // checkbox 对象数组
    bool*     track_checked;  // 选中状态数组
    int       episode_count;    // 队列长度
    lv_obj_t* action_bar;     // 底部操作栏, 无选中时隐藏
} PlaylistCtx;

static void playlist_set_all_checked(PlaylistCtx* ctx, bool val) {
    for (int i = 0; i < ctx->episode_count; i++) {
        ctx->track_checked[i] = val;
        if (ctx->track_cbs[i]) {
            if (val) lv_obj_add_state(ctx->track_cbs[i], LV_STATE_CHECKED);
            else     lv_obj_remove_state(ctx->track_cbs[i], LV_STATE_CHECKED);
        }
    }
}

static void playlist_update_sel_label(PlaylistCtx* ctx) {
    int n = 0;
    for (int i = 0; i < ctx->episode_count; i++) {
        if (ctx->track_checked[i]) n++;
    }

    if (ctx->sel_label) {
        lv_label_set_text_fmt(ctx->sel_label, "%d", n);
    }

    /* 操作栏显隐: 无选中时隐藏 */
    if (ctx->action_bar) {
        if (n > 0) {
            lv_obj_clear_flag(ctx->action_bar, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(ctx->action_bar, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

/* ── 全选开关 ── */
static void playlist_on_select_all(lv_event_t* e) {
    PlaylistCtx* ctx = lv_event_get_user_data(e);
    lv_obj_t* sw = lv_event_get_current_target_obj(e);
    playlist_set_all_checked(ctx, lv_obj_has_state(sw, LV_STATE_CHECKED));
    playlist_update_sel_label(ctx);
}

/* ── 单个 checkbox 变更 ── */
static void playlist_on_checkbox_changed(lv_event_t* e) {
    lv_obj_t* cb = lv_event_get_current_target_obj(e);
    int idx = (int)(uintptr_t)lv_obj_get_user_data(cb);
    PlaylistCtx* ctx = lv_event_get_user_data(e);
    ctx->track_checked[idx] = lv_obj_has_state(cb, LV_STATE_CHECKED);
    playlist_update_sel_label(ctx);
}

static void on_playlist(lv_event_t* e);

/* ── 移除选中 ── */
static void playlist_on_remove(lv_event_t* e) {
    PlaylistCtx* ctx = lv_event_get_user_data(e);
    podcast_key_t* old_q = g_podcast_app.model->queue;
    int  old_n = g_podcast_app.model->queue_count;
    int  old_idx = g_podcast_app.model->queue_index;

    // 统计保留数量
    int keep_n = 0;
    for (int i = 0; i < old_n; i++) {
        if (!ctx->track_checked[i]) keep_n++;
    }
    if (keep_n == 0) {
        if (!podcast_model_set_queue(&g_podcast_app, NULL, 0)) return;
    } else {
        podcast_key_t* new_q = malloc(sizeof(*new_q) * keep_n);
        if (!new_q) return;
        int wi = 0, new_qi = 0;
        for (int i = 0; i < old_n; i++) {
            if (!ctx->track_checked[i]) {
                new_q[wi] = old_q[i];
                if (i == old_idx) new_qi = wi;
                wi++;
            }
        }
        // 更新 queue_index: 如果当前播放项被移除，停留在下一个
        if (ctx->track_checked[old_idx]) new_qi = (new_qi < keep_n) ? new_qi : (keep_n > 0 ? keep_n - 1 : 0);
        bool saved=podcast_model_set_queue_at(&g_podcast_app,new_q,keep_n,new_qi);
        free(new_q);
        if(!saved)return;
    }

    // 关闭弹窗并重新打开刷新内容
    lv_obj_delete(ctx->overlay);
    // 重新弹出
    on_playlist(NULL);
}

/* ── 删除上下文回调 ── */
static void playlist_ctx_cleanup(lv_event_t* e) {
    PlaylistCtx* ctx = lv_event_get_user_data(e);
    if (!ctx) return;
    if (ctx->track_cbs) free(ctx->track_cbs);
    if (ctx->track_checked) free(ctx->track_checked);
    free(ctx);
}

/* ── 格式化时长 ── */
static void playlist_fmt_time(int sec, char* buf, int sz) {
    snprintf(buf, sz, "%d:%02d", sec / 60, sec % 60);
}

static void on_playlist(lv_event_t* e) {
    (void)e;

    int q_count = g_podcast_app.model->queue_count;
    lv_bottom_sheet_t* bs = lv_bottom_sheet_create(NULL);
    lv_obj_t* content = lv_bottom_sheet_get_content(bs);
    lv_obj_set_flex_grow(content, 1);                     // 填满 sheet 剩余高度
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(content, 0, 0);
    lv_obj_set_style_pad_all(content, 0, 0);
    lv_obj_set_scroll_dir(content, LV_DIR_NONE);
    lv_obj_set_scrollbar_mode(content, LV_SCROLLBAR_MODE_OFF);

    /* ── 分配上下文 ── */
    PlaylistCtx* ctx = malloc(sizeof(PlaylistCtx));
    memset(ctx, 0, sizeof(PlaylistCtx));
    ctx->overlay = bs->overlay;
    ctx->episode_count = q_count;
    ctx->track_checked = malloc(sizeof(bool) * q_count);
    memset(ctx->track_checked, 0, sizeof(bool) * q_count);
    ctx->track_cbs = malloc(sizeof(lv_obj_t*) * q_count);
    memset(ctx->track_cbs, 0, sizeof(lv_obj_t*) * q_count);
    lv_obj_add_event_cb(bs->overlay, playlist_ctx_cleanup, LV_EVENT_DELETE, ctx);

    /* ── 列表头: 全选 switch | ALL | Title | Time ── */
    lv_obj_t* lh = lv_obj_create(content);
    lv_obj_set_size(lh, LV_PCT(100), 28);
    lv_obj_set_style_border_width(lh, 0, 0);
    lv_obj_set_style_bg_color(lh, lv_color_hex(0xFAFAFA), 0);
    lv_obj_set_style_pad_all(lh, 0, 0);

    lv_obj_t* sw = lv_switch_create(lh);
    lv_obj_set_size(sw, 40, 22);
    lv_obj_align(sw, LV_ALIGN_LEFT_MID, 4, 0);
    lv_obj_add_event_cb(sw, playlist_on_select_all, LV_EVENT_VALUE_CHANGED, ctx);

    lv_obj_t* sw_label = lv_label_create(lh);
    lv_label_set_text(sw_label, tr(STR_ALL));
    lv_obj_align(sw_label, LV_ALIGN_LEFT_MID, 48, 0);
    lv_obj_set_style_text_font(sw_label, g_cjk_font, 0);
    lv_obj_set_style_text_color(sw_label, lv_color_hex(0x666666), 0);

    lv_obj_t* lhdr = lv_label_create(lh);
    lv_label_set_text(lhdr, tr(STR_TITLE));
    lv_obj_align(lhdr, LV_ALIGN_LEFT_MID, 100, 0);
    lv_obj_set_style_text_font(lhdr, g_cjk_font, 0);
    lv_obj_set_style_text_color(lhdr, lv_color_hex(0xAAAAAA), 0);

    lv_obj_t* rhdr = lv_label_create(lh);
    lv_label_set_text(rhdr, tr(STR_TIME));
    lv_obj_align(rhdr, LV_ALIGN_RIGHT_MID, -8, 0);
    lv_obj_set_style_text_font(rhdr, g_cjk_font, 0);
    lv_obj_set_style_text_color(rhdr, lv_color_hex(0xAAAAAA), 0);

    /* ── 曲目列表 (可滚动，flex_grow 占据剩余空间) ── */
    lv_obj_t* list = lv_obj_create(content);
    lv_obj_set_width(list, LV_PCT(100));
    lv_obj_set_flex_grow(list, 1);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_bg_color(list, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_pad_all(list, 0, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_AUTO);

    for (int i = 0; i < q_count; i++) {
        podcast_key_t tid = g_podcast_app.model->queue[i];
        const Episode* t = podcast_model_get_episode_by_id(&g_podcast_app, tid);
        if (!t) continue;

        /* row */
        lv_obj_t* row = lv_obj_create(list);
        lv_obj_set_size(row, LV_PCT(100), 32);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_bg_color(row, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_pad_all(row, 0, 0);

        /* 当前播放项高亮 */
        if (i == g_podcast_app.model->queue_index) {
            lv_obj_set_style_bg_color(row, lv_color_hex(0xE3F2FD), 0);
        }

        /* checkbox */
        lv_obj_t* cb = lv_checkbox_create(row);
        lv_obj_set_width(cb, 24);
        lv_obj_align(cb, LV_ALIGN_LEFT_MID, 4, 0);
        lv_obj_set_style_pad_all(cb, 0, 0);
        lv_obj_set_user_data(cb, (void*)(uintptr_t)i);
        lv_obj_add_event_cb(cb, playlist_on_checkbox_changed, LV_EVENT_VALUE_CHANGED, ctx);
        ctx->track_cbs[i] = cb;

        /* 序号 */
        char num[12];
        snprintf(num, sizeof(num), "%02d", i + 1);
        lv_obj_t* n = lv_label_create(row);
        lv_label_set_text(n, num);
        lv_obj_align(n, LV_ALIGN_LEFT_MID, 32, 0);
        lv_obj_set_style_text_color(n, lv_color_hex(0x999999), 0);
        lv_obj_set_style_text_font(n, g_cjk_font, 0);

        /* 标题 */
        lv_obj_t* title = lv_label_create(row);
        lv_label_set_text(title, t->title);
        lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
        lv_obj_align(title, LV_ALIGN_LEFT_MID, 56, 0);
        lv_obj_set_style_text_font(title, g_cjk_font, 0);
        lv_obj_set_style_text_color(title, lv_color_hex(0x333333), 0);

        /* 时长 — 未知（duration_sec<=0）时不显示，避免 0:00 误导 */
        if (t->duration_sec > 0) {
            char ds[16]; playlist_fmt_time(t->duration_sec, ds, sizeof(ds));
            lv_obj_t* d = lv_label_create(row);
            lv_label_set_text(d, ds);
            lv_obj_align(d, LV_ALIGN_RIGHT_MID, -8, 0);
            lv_obj_set_style_text_color(d, lv_color_hex(0x999999), 0);
            lv_obj_set_style_text_font(d, g_cjk_font, 0);
        }

        /* 底部分隔线 */
        lv_obj_t* line = lv_obj_create(row);
        lv_obj_set_size(line, LV_PCT(100), 1);
        lv_obj_align(line, LV_ALIGN_BOTTOM_MID, 0, 0);
        lv_obj_set_style_bg_color(line, lv_color_hex(0xEEEEEE), 0);
        lv_obj_set_style_border_width(line, 0, 0);
    }

    /* ── 底部操作栏 ── */
    lv_obj_t* bar4 = lv_obj_create(content);
    lv_obj_set_size(bar4, LV_PCT(100), 36);
    lv_obj_set_style_border_width(bar4, 0, 0);
    lv_obj_set_style_bg_color(bar4, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_pad_all(bar4, 4, 0);
    lv_obj_set_flex_flow(bar4, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bar4, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(bar4, 8, 0);
    lv_obj_set_scrollbar_mode(bar4, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(bar4, LV_OBJ_FLAG_HIDDEN);  /* 初始隐藏, 选中后显示 */
    ctx->action_bar = bar4;

    ctx->sel_label = lv_label_create(bar4);
    lv_obj_set_width(ctx->sel_label, 30);
    lv_label_set_text(ctx->sel_label, "0");
    lv_obj_set_style_text_align(ctx->sel_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(ctx->sel_label, lv_color_hex(0x1976D2), 0);
    lv_obj_set_style_text_font(ctx->sel_label, g_cjk_font, 0);

    lv_obj_t* sp = lv_obj_create(bar4);
    lv_obj_remove_style_all(sp);
    lv_obj_set_flex_grow(sp, 1);

    lv_obj_t* rm = lv_button_create(bar4);
    lv_obj_set_size(rm, 80, 28);
    lv_obj_set_style_bg_color(rm, lv_color_hex(0xF44336), 0);
    lv_obj_t* rml = lv_label_create(rm);
    lv_label_set_text(rml, tr(STR_REMOVE));
    lv_obj_center(rml);
    lv_obj_set_style_text_color(rml, lv_color_hex(0xFFFFFF), 0);
    lv_obj_add_event_cb(rm, playlist_on_remove, LV_EVENT_CLICKED, ctx);

    lv_bottom_sheet_set_height(bs, LV_PCT(80));
}

// ---- 定时关机 radio 互斥上下文 ----
typedef struct {
    lv_obj_t* cb_time;
    lv_obj_t* cb_tracks;
    lv_obj_t* inp_time;
    lv_obj_t* inp_tracks;
} timer_radio_ctx_t;

static void _set_input_enabled(lv_obj_t* inp, bool enabled) {
    if (!inp) return;
    if (enabled) {
        lv_obj_remove_state(inp, LV_STATE_DISABLED);
    } else {
        lv_obj_add_state(inp, LV_STATE_DISABLED);
    }
}

static void on_timer_radio_cb(lv_event_t* e) {
    lv_obj_t* cb = lv_event_get_target(e);
    timer_radio_ctx_t* ctx = lv_event_get_user_data(e);

    if (cb == ctx->cb_time) {
        lv_obj_add_state(ctx->cb_time, LV_STATE_CHECKED);
        lv_obj_remove_state(ctx->cb_tracks, LV_STATE_CHECKED);
        _set_input_enabled(ctx->inp_time, true);
        _set_input_enabled(ctx->inp_tracks, false);
    } else {
        lv_obj_add_state(ctx->cb_tracks, LV_STATE_CHECKED);
        lv_obj_remove_state(ctx->cb_time, LV_STATE_CHECKED);
        _set_input_enabled(ctx->inp_tracks, true);
        _set_input_enabled(ctx->inp_time, false);
    }
}

static void delete_radio_ctx_cb(lv_event_t* e) {
    timer_radio_ctx_t* ctx = lv_event_get_user_data(e);
    if (ctx) free(ctx);
}

static void on_timer_confirm(lv_event_t* e) {
    lv_bottom_sheet_t* bs = lv_event_get_user_data(e);
    printf("[INF] Sleep timer confirmed\n"); fflush(stdout);
    lv_bottom_sheet_close(bs);
}

static void on_timer(lv_event_t* e) {
    (void)e;
    lv_bottom_sheet_t* bs = lv_bottom_sheet_create(NULL);
    lv_obj_t* content = lv_bottom_sheet_get_content(bs);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(content, 12, 0);
    lv_obj_set_style_pad_all(content, 16, 0);

    timer_radio_ctx_t* radio_ctx = malloc(sizeof(timer_radio_ctx_t));
    memset(radio_ctx, 0, sizeof(timer_radio_ctx_t));

    // ---- Stop by time (默认选中) ----
    lv_obj_t* row_time = lv_obj_create(content);
    lv_obj_remove_style_all(row_time);
    lv_obj_set_size(row_time, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row_time, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(row_time, 0, 0);

    radio_ctx->cb_time = lv_checkbox_create(row_time);
    lv_checkbox_set_text(radio_ctx->cb_time, tr(STR_STOP_BY_TIME));
    lv_obj_add_state(radio_ctx->cb_time, LV_STATE_CHECKED);

    radio_ctx->inp_time = lv_number_input_create(row_time, NULL, 15, 5, tr(STR_MINUTES));
    lv_num_input_set_height(radio_ctx->inp_time, 32);
    lv_obj_set_style_margin_top(radio_ctx->inp_time, 6, 0);
    lv_obj_set_style_pad_left(radio_ctx->inp_time, 16, 0);

    // ---- Stop by tracks ----
    lv_obj_t* row_tracks = lv_obj_create(content);
    lv_obj_remove_style_all(row_tracks);
    lv_obj_set_size(row_tracks, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row_tracks, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(row_tracks, 0, 0);

    radio_ctx->cb_tracks = lv_checkbox_create(row_tracks);
    lv_checkbox_set_text(radio_ctx->cb_tracks, tr(STR_STOP_BY_TRACKS));

    radio_ctx->inp_tracks = lv_number_input_create(row_tracks, NULL, 1, 1, tr(STR_TRACKS));
	lv_num_input_set_height(radio_ctx->inp_tracks, 32);
    lv_obj_set_style_margin_top(radio_ctx->inp_tracks, 6, 0);
    lv_obj_set_style_pad_left(radio_ctx->inp_tracks, 16, 0);
    _set_input_enabled(radio_ctx->inp_tracks, false);

    lv_obj_add_event_cb(radio_ctx->cb_time,   on_timer_radio_cb, LV_EVENT_CLICKED, radio_ctx);
    lv_obj_add_event_cb(radio_ctx->cb_tracks, on_timer_radio_cb, LV_EVENT_CLICKED, radio_ctx);
    lv_obj_add_event_cb(bs->overlay, delete_radio_ctx_cb, LV_EVENT_DELETE, radio_ctx);

    lv_obj_t* btn = lv_button_create(content);
    lv_obj_set_size(btn, LV_PCT(100), 36);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x1976D2), 0);
    lv_obj_t* bl = lv_label_create(btn);
    lv_label_set_text(bl, tr(STR_CONFIRM));
    lv_obj_center(bl);
    lv_obj_set_style_text_color(bl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_add_event_cb(btn, on_timer_confirm, LV_EVENT_CLICKED, bs);

    /* height: auto (LV_SIZE_CONTENT by default) */
}

static void fmt_time(int sec, char* buf, int sz) {
    snprintf(buf, sz, "%d:%02d", sec / 60, sec % 60);
}

static lv_obj_t* build_player_page(struct PodcastApp* app, void* user_data) {
    /* Determine whether we came from a pushed page (channel or recently-played,
     * have user_data) or from the tab bar (no user_data). Only show the back
     * button when navigating from a pushed page so the user can return. */
    bool from_channel = (user_data != NULL);

    player_open_arg_t *arg = (player_open_arg_t *)user_data;
    podcast_key_t eid = PODCAST_KEY_NONE;
    bool is_raw = false;
    const char *raw_path = NULL;
    if (arg) {
        if (podcast_key_valid(arg->episode_id)) {
            eid = arg->episode_id;
        } else if (arg->path[0]) {
            raw_path = arg->path;
            is_raw   = true;
        }
    }

    /* A local file path (Recently Played) is played directly — it has no episode
     * record to hand to the episode-keyed player. */
    if (podcast_key_valid(eid)) {
        podcast_controller_play_episode(app, eid);
    } else if (is_raw) {
        podcast_model_set_playing(app,hal_audio_play_file(raw_path)); /* resumes from play_history */
    }

    /* Derive the display title from the raw path while it is still valid. */
    char raw_title[256];
    if (is_raw) {
        const char *base = strrchr(raw_path, '/');
        base = base ? base + 1 : raw_path;
        /* Bounded copy: raw_path is 2560 bytes, raw_title only 256. */
        snprintf(raw_title, sizeof(raw_title), "%.*s",
                 (int)sizeof(raw_title) - 1, base);
        char *dot = strrchr(raw_title, '.');
        if (dot && dot != raw_title) *dot = '\0';
    }

    if (arg) free(arg);
    arg = NULL; raw_path = NULL;

    /* Fallback: no user_data means we're coming from tab bar — show what's playing */
    if (!podcast_key_valid(eid) && !is_raw) eid = podcast_model_get_current_episode_id(app);

    const Episode* ep = podcast_model_get_episode_by_id(app, eid);
    const Channel* ch = ep ? podcast_model_get_channel_by_id(app, ep->channel_id) : NULL;

    const char* tname;
    const char* tartist;
    int duration;
    if (is_raw) {
        tname    = raw_title;
        tartist  = "";
        duration = 0;   /* filled by the decoder via the position poll timer */
    } else {
        tname    = ep ? ep->title : tr(STR_NOTHING_PLAYING);
        tartist  = ch ? ch->artist : "";
        duration = ep ? ep->duration_sec : 0;
    }

    /* For a downloaded (local) file the feed duration can be wrong; trust the
     * real length so the progress bar and time labels match the audio.
     * (Episode flow only — raw_path has no episode.)  The real duration is
     * already persisted in the local library bucket at download/recovery time,
     * so look it up from the in-RAM model — a full-file ADTS probe here froze
     * the player page for seconds on every open. */
    char media[2560];
    if (!is_raw) podcast_controller_media_for_episode(app, eid, media, sizeof(media));
    if (!is_raw && strncmp(media, "/sdcard/", 8) == 0) {
        int real = library_duration_for_path(app, media);
        if (real > 0) duration = real;
    }

    Page page = lv_page_create(NULL, from_channel, page_navigator_navigate_back, &app->view->page_nav);
    int container_h = lv_display_get_vertical_resolution(lv_display_get_default())
                      - LV_STATUS_BAR_HEIGHT - LV_PAGE_HEADER_HEIGHT - TAB_BAR_HEIGHT;
    lv_obj_set_height(page.container, container_h);

    // 内容区
    lv_obj_t* main = page.container;
    lv_obj_set_flex_flow(main, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(main, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_all(main, 0, 0);
    lv_obj_set_style_pad_bottom(main, 16, 0);   /* 内容整体上移，避免底部按钮与 4-tab 栏重叠 */
    lv_obj_set_scrollbar_mode(main, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_scroll_dir(main, LV_DIR_NONE);

    // 封面 60x60
    lv_obj_t* cover = lv_obj_create(main);
    lv_obj_set_size(cover, 60, 60);
    lv_obj_set_style_bg_color(cover, lv_color_hex(0x1976D2), 0);
    lv_obj_set_style_border_width(cover, 0, 0);
    lv_obj_set_style_radius(cover, 8, 0);
    lv_obj_t* ci = lv_label_create(cover);
    lv_label_set_text(ci, LV_SYMBOL_AUDIO);
    lv_obj_center(ci);
    lv_obj_set_style_text_color(ci, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(ci, g_cjk_font, 0);

    // 歌名 — 固定宽度（与进度条等宽），超长横向循环滚动（同任务下载标题）
    {
        lv_point_t tsz;
        lv_text_get_size(&tsz, tname, g_cjk_font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        int32_t screen_w = lv_display_get_horizontal_resolution(lv_display_get_default());
        int32_t title_w  = screen_w * 85 / 100;   /* = LV_PCT(85)，与进度条等宽 */

        lv_obj_t* tn_box = lv_obj_create(main);
        lv_obj_set_size(tn_box, LV_PCT(85), tsz.y > 0 ? tsz.y : 24);
        lv_obj_set_style_pad_all(tn_box, 0, 0);
        lv_obj_set_style_border_width(tn_box, 0, 0);
        lv_obj_set_style_bg_opa(tn_box, LV_OPA_TRANSP, 0);
        lv_obj_set_style_margin_top(tn_box, 8, 0);
        lv_obj_clear_flag(tn_box, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(tn_box, LV_OBJ_FLAG_OVERFLOW_VISIBLE);   /* 裁剪超出的标题文本 */

        lv_obj_t* tn = lv_label_create(tn_box);
        lv_label_set_text(tn, tname);
        lv_obj_set_style_text_font(tn, g_cjk_font, 0);

        /* 标题过长 → 横向滚动到尾部展示完整标题，停 2s 后回到起点循环 */
        if (tsz.x > title_w) {
            lv_obj_align(tn, LV_ALIGN_LEFT_MID, 0, 0);
            int32_t scroll_end = title_w - tsz.x;       /* 负值：向左滚动 */
            uint32_t dur = (uint32_t)(-scroll_end) * 12; /* ~12 ms/px */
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
    }

    // 歌手
    lv_obj_t* ta = lv_label_create(main);
    lv_label_set_text(ta, tartist);
    lv_obj_set_style_text_color(ta, lv_color_hex(0x888888), 0);
    lv_obj_set_style_text_font(ta, g_cjk_font, 0);
    lv_obj_set_style_margin_top(ta, -8, 0);   /* 名称以下整体上移 8px（歌手/进度条/时间/按钮随之上移） */

    /* ── PlayerCtx: position polling ────────────────────────────────── */
    PlayerCtx *pctx = (PlayerCtx *)calloc(1, sizeof(PlayerCtx));
    pctx->duration  = duration;
    pctx->episode_id = eid;
    pctx->channel_id = ep ? ep->channel_id : PODCAST_KEY_NONE;

    /* Restore saved position if resuming (episode flow only — raw-path resume is
     * handled inside audio_player via play_history byte offset, not here). */
    int saved_pos = (podcast_key_valid(eid)) ? playback_get_position(eid) : 0;
    if (saved_pos > 0 && saved_pos < duration) {
        /* Resume from saved position — just show it on the bar.
         * Actual audio seek would need audio_player support. */
    }

    // 进度条（可拖动 seek）—— 细胶囊轨道（前景/背景等高），圆形把手
    lv_obj_t* pbar = lv_slider_create(main);
    lv_obj_set_size(pbar, LV_PCT(85), 6);             /* 6px 细轨道：原 12px 的一半 */
    lv_obj_set_style_pad_hor(pbar, 0, 0);             /* 轨道左右满宽 */
    lv_obj_set_style_radius(pbar, 3, LV_PART_MAIN);       /* 背景（浅蓝）胶囊 */
    lv_obj_set_style_radius(pbar, 3, LV_PART_INDICATOR);  /* 前景（深蓝）胶囊，与背景等高 */
    lv_obj_set_style_pad_all(pbar, 4, LV_PART_KNOB);  /* 把手直径 6→14px（保持原大小） */
    lv_slider_set_range(pbar, 0, duration > 0 ? duration : 1);
    lv_slider_set_value(pbar, saved_pos, LV_ANIM_OFF);
    pctx->pbar = pbar;
    lv_obj_add_event_cb(pbar, on_pbar_pressed,       LV_EVENT_PRESSED,       pctx);
    lv_obj_add_event_cb(pbar, on_pbar_value_changed, LV_EVENT_VALUE_CHANGED, pctx);
    lv_obj_add_event_cb(pbar, on_pbar_released,      LV_EVENT_RELEASED,      pctx);

    // 时间
    lv_obj_t* ptime = lv_obj_create(main);
    lv_obj_set_size(ptime, LV_PCT(85), 18);
    lv_obj_set_style_border_width(ptime, 0, 0);
    lv_obj_set_style_bg_opa(ptime, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(ptime, 0, 0);

    char tbuf[16]; fmt_time(saved_pos, tbuf, sizeof(tbuf));
    lv_obj_t* ct = lv_label_create(ptime);
    lv_label_set_text(ct, tbuf);
    lv_obj_align(ct, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_text_font(ct, g_cjk_font, 0);
    pctx->time_label = ct;

    char dbuf[16]; fmt_time(duration, dbuf, sizeof(dbuf));
    lv_obj_t* dt = lv_label_create(ptime);
    lv_label_set_text(dt, dbuf);
    lv_obj_align(dt, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_text_font(dt, g_cjk_font, 0);
    pctx->total_label = dt;

    /* Position poll timer — 500ms */
    pctx->pos_timer = lv_timer_create(player_pos_timer_cb, 500, pctx);

    /* Cleanup on page/screen delete */
    lv_obj_add_event_cb(page.screen, player_ctx_cleanup, LV_EVENT_DELETE, pctx);

    // 控制按钮 (5个)
    lv_obj_t* row = lv_obj_create(main);
    lv_obj_set_size(row, LV_PCT(100), 40);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(row, 4, 0);
    lv_obj_set_scrollbar_mode(row, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_scroll_dir(row, LV_DIR_NONE);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    struct { const char* sym; void (*cb)(lv_event_t*); void* ud; } btns[] = {
        {LV_SYMBOL_LIST,  on_playlist, NULL},
        {LV_SYMBOL_PREV,  on_prev,     NULL},
        {LV_SYMBOL_PLAY,  on_play_pause,NULL},
        {LV_SYMBOL_NEXT,  on_next,     NULL},
        {LV_SYMBOL_STOP,  on_timer,    NULL},
    };
    for (int i = 0; i < 5; i++) {
        lv_obj_t* b = lv_button_create(row);
        lv_obj_set_size(b, 36, 36);
        lv_obj_set_style_radius(b, 18, 0);
        if (i == 2) lv_obj_set_style_bg_color(b, lv_color_hex(0x1976D2), 0);
        lv_obj_t* l = lv_label_create(b);
        lv_label_set_text(l, btns[i].sym);
        lv_obj_center(l);
        if (i == 2) lv_obj_set_style_text_color(l, lv_color_hex(0xFFFFFF), 0);
        if (i == 2) pctx->pp_label = l;
        void* ud = (i == 2) ? (void*)l : btns[i].ud;
        lv_obj_add_event_cb(b, btns[i].cb, LV_EVENT_CLICKED, ud);
    }

    podcast_view_create_bottom_tab_bar(page.screen, TAB_PLAYER);
    printf("[INF] Player page built\n"); fflush(stdout);
    return page.screen;
}

void podcast_view_player_init_registry(struct PodcastApp* app) {
    PAGE_REGISTE(app, PAGE_PLAYER, build_player_page);
}
