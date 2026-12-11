#include <stdlib.h>
#include <string.h>
#include "lvgl.h"
#include "controller.h"
#include "app.h"
#include "model.h"
#include "view.h"
#include "audio_player.h"
#include "play_history.h"
#include "app_event.h"
#include "sleep_monitor.h"
#include "lv_toast.h"
#include "lang.h"
#include "esp_log.h"

static const char *TAG = "player_ctrl";

/* Mutable state not owned by the model (kept out of PlayerModel so it survives
 * page rebuilds and is reset on app restart). */
typedef struct {
    lv_timer_t *poll_timer;   /* natural-end detection */
    bool        was_playing;  /* last poll's is_playing() — for finish edge */
    bool        user_paused;  /* user explicitly paused (suppresses auto-advance) */
} PlayerCtrlCtx;

static PlayerCtrlCtx s_ctx;

static void ctl_play_path(struct PlayerApp *app, const char *path);
static void ctl_poll_timer_cb(lv_timer_t *t);
static void ctl_on_key_event(app_event_t event, const void *data);
static bool ctl_auto_power_off_allowed(void);

/* ── Lifecycle ───────────────────────────────────────────────────────────── */

void player_controller_init(struct PlayerApp* app) {
    app->controller = (PlayerController*)malloc(sizeof(PlayerController));
    if (!app->controller) {
        ESP_LOGE(TAG, "memory allocation failed");
        return;
    }
    app->controller->model = NULL;
    app->controller->view = NULL;

    memset(&s_ctx, 0, sizeof(s_ctx));
    s_ctx.poll_timer = lv_timer_create(ctl_poll_timer_cb, 500, NULL);

    app_event_register(ctl_on_key_event);
    /* Never auto power-off while music is playing (mirrors the podcast app). */
    sleep_monitor_set_power_off_check(ctl_auto_power_off_allowed);

    ESP_LOGI(TAG, "init done");
}

void player_controller_deinit(struct PlayerApp* app) {
    sleep_monitor_set_power_off_check(NULL);
    app_event_unregister(ctl_on_key_event);
    if (s_ctx.poll_timer) {
        lv_timer_delete(s_ctx.poll_timer);
        s_ctx.poll_timer = NULL;
    }

    /* Stop any live playback before tearing the app down — otherwise the ADF
     * pipeline keeps running after the UI is gone (mirrors radio_controller_deinit). */
    if (audio_player_is_active()) audio_player_stop();

    if (app->controller) {
        free(app->controller);
        app->controller = NULL;
    }
    ESP_LOGI(TAG, "deinit done");
}

/* ── Power-off safety gate ──────────────────────────────────────────────── */

static bool ctl_auto_power_off_allowed(void)
{
    return !audio_player_is_playing();
}

/* ── Key events (physical play/pause / next / prev) ─────────────────────── */

static void ctl_on_key_event(app_event_t event, const void *data)
{
    (void)data;
    if (g_player_app.stopping) return;

    if (event == APP_EVENT_KEY_PLAY_PAUSE) {
        player_controller_toggle_play_pause(&g_player_app);
    } else if (event == APP_EVENT_KEY_NEXT_TRACK) {
        player_controller_play_next(&g_player_app);
    } else if (event == APP_EVENT_KEY_PREV_TRACK) {
        player_controller_play_prev(&g_player_app);
    }
}

/* ── Natural-end poll ───────────────────────────────────────────────────── */

static void ctl_poll_timer_cb(lv_timer_t *t)
{
    (void)t;
    if (g_player_app.stopping) return;
    PlayerModel *m = g_player_app.model;
    if (!m) return;

    /* Force finish detection — get_position_sec() flips `playing` false when
     * the I2S sink reaches FINISHED/STOPPED/ERROR. */
    audio_player_get_position_sec();

    bool playing = audio_player_is_playing();
    bool ended = s_ctx.was_playing && !playing && !s_ctx.user_paused;
    s_ctx.was_playing = playing;

    if (!ended || m->queue_count == 0) return;

    char finished[PLAYER_PATH_MAX];
    strncpy(finished, m->current_file, sizeof(finished) - 1);
    finished[sizeof(finished) - 1] = '\0';

    /* Tear down the finished pipeline and reset its resume position so a
     * future play of this file restarts from 0:00. */
    audio_player_stop();
    if (finished[0]) play_history_remove(finished);

    if (m->loop_mode == PLAYER_LOOP_SINGLE) {
        /* Repeat the current track from the beginning. */
        ctl_play_path(&g_player_app, finished);
    } else if (m->queue_index + 1 < m->queue_count) {
        m->queue_index++;
        ctl_play_path(&g_player_app, m->queue[m->queue_index]);
    } else {
        lv_toast_show(tr(STR_PLAYER_END_OF_LIST), 2000);
    }
}

/* ── Playback ───────────────────────────────────────────────────────────── */

static void ctl_play_path(struct PlayerApp *app, const char *path) {
    if (!app || !app->model || !path || !path[0]) return;

    audio_player_init();
    bool ok = audio_player_play(path);
    if (ok) {
        strncpy(app->model->current_file, path, PLAYER_PATH_MAX - 1);
        app->model->current_file[PLAYER_PATH_MAX - 1] = '\0';
        s_ctx.user_paused = false;
    } else {
        lv_toast_show(tr(STR_PLAYER_FAILED_TO_PLAY), 2000);
    }
}

void player_controller_play_file(struct PlayerApp* app, const char* path) {
    if (!app || !app->model || !path) return;

    /* Build a queue of the tapped file's siblings so next/prev and
     * sequential auto-advance have something to walk. */
    player_model_build_queue(app, path);
    ctl_play_path(app, path);
}

void player_controller_play_next(struct PlayerApp* app) {
    if (!app || !app->model) return;
    PlayerModel *m = app->model;
    if (m->queue_count == 0 || m->queue_index + 1 >= m->queue_count) return; /* tail — no-op */
    m->queue_index++;
    ctl_play_path(app, m->queue[m->queue_index]);
}

void player_controller_play_prev(struct PlayerApp* app) {
    if (!app || !app->model) return;
    PlayerModel *m = app->model;
    if (m->queue_count == 0 || m->queue_index <= 0) return; /* head — no-op */
    m->queue_index--;
    ctl_play_path(app, m->queue[m->queue_index]);
}

void player_controller_toggle_play_pause(struct PlayerApp* app) {
    (void)app;
    if (!audio_player_is_active()) return;
    bool playing = audio_player_is_playing();
    audio_player_pause(playing);   /* toggle: playing → pause, paused → resume */
    s_ctx.user_paused = playing;   /* true iff we just paused */
}

void player_controller_toggle_loop(struct PlayerApp* app) {
    if (!app || !app->model) return;
    app->model->loop_mode = (app->model->loop_mode == PLAYER_LOOP_SINGLE)
                                ? PLAYER_LOOP_SEQUENTIAL
                                : PLAYER_LOOP_SINGLE;
}

/* ── Navigation helpers ─────────────────────────────────────────────────── */

void player_nav_push(struct PlayerApp* app, int from, int to) {
    if (!app || !app->model) return;
    app->model->current_page = to;
    PAGE_NAVIGATE_TO(app, from, to, NULL);
}

void player_nav_replace(struct PlayerApp* app, int to) {
    if (!app || !app->model) return;
    app->model->current_page = to;
    page_navigator_navigate_to(&app->view->page_nav, app, to, NULL);
}

void player_go_up(struct PlayerApp* app) {
    if (!app || !app->model) return;
    char *dir = app->model->current_dir;
    if (!dir[0] || strcmp(dir, PLAYER_SD_ROOT) == 0) {
        strcpy(dir, PLAYER_SD_ROOT);
    } else {
        char *slash = strrchr(dir, '/');
        if (slash == dir) {
            strcpy(dir, PLAYER_SD_ROOT);   /* "/foo" → root */
        } else if (slash) {
            *slash = '\0';                  /* "/a/b" → "/a" */
        }
    }
    player_nav_replace(app, PAGE_FILES);
}
