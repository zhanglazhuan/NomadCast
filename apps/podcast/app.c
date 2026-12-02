#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "lvgl.h"
#include "esp_log.h"
#include "app_manager.h"
#include "page_navigator.h"
#include "app.h"
#include "model.h"
#include "task_store.h"
#include "view.h"
#include "controller.h"
#include "cache.h"
#include "local_cache.h"
#include "hal.h"
#include "flash_store.h"
#include "lang.h"

PodcastApp g_podcast_app;

static const char *TAG = "podcast_app";

/* Icon */
extern const lv_image_dsc_t ic_podcasts_60x60;

/* ── Startup: splash → init → navigate to network ────────────────────── */
/* (follows pc_demo/podcast/app.c podcast_app_startup pattern) */

static bool podcast_app_start(lv_obj_t *root, lv_group_t *group)
{
    (void)root; (void)group;

    podcast_model_init(&g_podcast_app);
    if (!g_podcast_app.model) return false;
    if (task_store_load(&g_podcast_app) < 0) return false;

    /* Seed the local library from .meta.json BEFORE any completion can rewrite
     * it — otherwise the first cache_local_add of the session starts from an
     * empty model and truncates every earlier session's entries. */
    cache_local_init(&g_podcast_app);

    /* Backfill: recover completed downloads missing from the index (lost to a
     * truncated/interrupted .meta.json, or boots that never loaded it). Keyed
     * by episode id so already-present entries aren't duplicated. */
    {
        PodcastModel *m = g_podcast_app.model;
        for (int i = 0; i < m->download_task_count; i++) {
            DownloadTask *t = &m->download_tasks[i];
            if (t->status == DOWNLOAD_STATUS_COMPLETED && t->episode_id > 0 &&
                !cache_local_has_episode(&g_podcast_app, t->episode_id) &&
                !cache_local_has_path(&g_podcast_app, t->file_path)) {
                cache_local_add(&g_podcast_app, t->channel_id, t->channel_title,
                                t->episode_id, t->episode_title, t->audio_url,
                                t->duration_sec, t->file_path, t->collection_id,
                                t->pub_date);
            }
        }
    }

    cache_playback_init(&g_podcast_app);
    podcast_view_init(&g_podcast_app);
    if (!g_podcast_app.view) return false;
    g_podcast_app.view->page_nav.nav_ctx = NULL;

    /* Init HTTP stack — must be before any network request */
    cache_init();
    http_client_init();

    /* ── Do the HTTP fetch NOW, before building complex UI ──
     * This matches t_podcast's execution model: HTTP runs with minimal
     * LVGL overhead.  We've found that after the network page (tabview,
     * FABs, etc.) is built, TLS handshakes to Apple CDN timeout.
     * Hypothesis: LVGL's rendering state interferes with TCP/IP stack. */
    podcast_controller_init(&g_podcast_app);
    if (!g_podcast_app.controller) return false;
    g_podcast_app.controller->model = g_podcast_app.model;
    g_podcast_app.controller->view  = g_podcast_app.view;
    if (hal_wifi_is_connected()) {
        ESP_LOGI(TAG, "WiFi connected, chart fetch on category select");
        podcast_controller_resume_downloads(&g_podcast_app);
        /* Chart is fetched on-demand when the user selects a category
         * from the dropdown — no auto-fetch at startup. */
        podcast_model_set_net_state(&g_podcast_app, NET_STATE_IDLE, NULL);
    } else {
        ESP_LOGI(TAG, "WiFi not connected, deferring fetch to network page");
        podcast_model_set_net_state(&g_podcast_app, NET_STATE_IDLE, NULL);
    }

    /* Show brief splash, then navigate to network page */
    lv_obj_t *splash = lv_obj_create(lv_screen_active());
    lv_obj_set_size(splash, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(splash, lv_color_hex(0x1976D2), 0);
    lv_obj_set_style_pad_all(splash, 0, 0);
    lv_obj_set_flex_flow(splash, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(splash, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *wel = lv_label_create(splash);
    lv_label_set_text(wel, tr(STR_WELCOME));
    lv_obj_set_style_text_color(wel, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_align(wel, LV_TEXT_ALIGN_CENTER, 0);

    lv_refr_now(NULL); lv_timer_handler(); lv_refr_now(NULL);

    lv_obj_del(splash);
    page_navigator_navigate_to(&g_podcast_app.view->page_nav,
                               &g_podcast_app, PAGE_NETWORK, NULL);

    ESP_LOGI(TAG, "Ready");
    return true;
}

static bool podcast_app_stop(void)
{
    if (!g_podcast_app.stopping) {
        /* Snapshot before stop resets the audio clock. Page cleanup runs after
         * the cooperative worker shutdown and would otherwise only see 0. */
        int eid = podcast_model_get_current_episode_id(&g_podcast_app);
        const Episode *ep = podcast_model_get_episode_by_id(&g_podcast_app, eid);
        int pos = hal_audio_get_position_sec();
        if (ep && pos > 0)
            cache_playback_set_position(eid, ep->channel_id, pos,
                                        hal_audio_get_duration_sec());
        cache_playback_save();
        hal_audio_stop();
    }
    g_podcast_app.stopping = true;
    if (!podcast_controller_deinit(&g_podcast_app)) return false;
    podcast_view_deinit(&g_podcast_app);
    podcast_model_deinit(&g_podcast_app);

    memset(&g_podcast_app, 0, sizeof(PodcastApp));
    return true;
}

static bool podcast_app_back(void)
{
    if (!g_podcast_app.view) return false;
    return page_navigator_navigate_pop(&g_podcast_app.view->page_nav, &g_podcast_app);
}

bool podcast_app_factory_reset(void)
{
    ESP_LOGI("podcast", "factory reset: erasing podcast settings");
    flash_erase_ns("podcast");
    return true;
}

/* ---- App descriptor ---- */

static application_t podcast_app_desc = {
    .name       = (char *)"Podcast",
    .icon       = &ic_podcasts_60x60,
    .start_func = podcast_app_start,
    .stop_func  = podcast_app_stop,
    .back_func  = podcast_app_back,
    .factory_reset_func = podcast_app_factory_reset,
    .hidden     = false,
    .category   = APP_CATEGORY_TOOLS,
};

void podcast_app_register(void)
{
    app_manager_add_application(&podcast_app_desc);
}

/* Legacy API */
void podcast_app_init(void)  { /* use register + start_func instead */ }
void podcast_app_deinit(void) { /* use stop_func instead */ }
