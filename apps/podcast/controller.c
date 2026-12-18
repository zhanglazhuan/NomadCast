#include "podcast_store.h"
#include "playback_store.h"
#include "play_history.h"
/**
 * @file controller.c — Podcast controller (ESP32 only)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <inttypes.h>
#include <time.h>
#include <sys/stat.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "controller.h"
#include "app.h"
#include "app_event.h"
#include "model.h"
#include "task_store.h"
#include "backend.h"
#include "cache.h"
#include "library_store.h"
#include "mp4_remux.h"
#include "hal.h"
#include "flash_store.h"
#include "lang.h"
#include "lv_status_bar.h"
#include "lv_toast.h"
#include "sleep_monitor.h"
#include "i_http_client.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "ff.h"      /* FatFS f_getfree — SD-mount check */
#include "cJSON.h"

static const char *TAG = "podcast_ctrl";

/* Forward decls (defined below their first use in the download worker). */
static void dl_scratch_path(const char *aac_path, char *out, int out_sz);
static void ctl_sleep_timer_cb(lv_timer_t *t);

/* ══════════════════════════════════════════════════════════════════════════
 * Controller private context — allocated on init, freed on deinit.
 * All mutable state lives here; no static globals.
 * ══════════════════════════════════════════════════════════════════════════ */

#define RSS_BLACKLIST_MAX     32
/* How long a channel stays blacklisted after a failed RSS fetch.  A transient
 * failure (one slow fetch, a brief server hiccup) must not permanently hide a
 * channel for the rest of the boot session — after this cooldown the next tap
 * retries the fetch. */
#define RSS_BLACKLIST_TTL_US  (60 * 1000000LL)

/* Auto-advance end-detection slack (seconds).  A genuine natural end lands the
 * I2S position within this many seconds of the decoder-reported duration.  A
 * mid-stream network stall that exhausts the retry budget also tears the
 * pipeline down, but its position stops far short of the duration — so anything
 * more than this far from the end is treated as a failure, not an episode end. */
#define PODCAST_END_SLACK_SEC 5

/* Auto-reconnect after a mid-stream network failure.  A prolonged outage
 * exhausts the HTTP stall retries in http_source.c and tears the pipeline down
 * part-way through an episode; instead of stopping, the player reconnects and
 * resumes from the saved position.  Bounded attempts + a backoff interval keep
 * a dead server from spinning the poll (which runs every 500 ms) in a tight
 * loop, and a stretch of successful playback resets the budget. */
#define AUTO_RECONNECT_MAX_ATTEMPTS   8
#define AUTO_RECONNECT_INTERVAL_US    (5 * 1000000LL)
#define AUTO_RECONNECT_OK_US          (15 * 1000000LL)

/* ── Download worker state ──────────────────────────────────────────── */
typedef struct {
    TaskHandle_t      task_handle;
    SemaphoreHandle_t sem;
    _Atomic bool      running;
    _Atomic int      speed_bps;
    _Atomic bool     active;
    _Atomic bool     parked;
    _Atomic int      avg_bps;
    _Atomic int      cur_remaining;
    _Atomic int      bytes_per_audio_sec;
    _Atomic bool     status_dirty;
    _Atomic int      current_task_id;
    _Atomic bool     abort_current;
    _Atomic bool     yield_to_audio;
    _Atomic bool     user_paused;
    int64_t next_index_retry_us;
} DownloadCtx;

/* ── Artwork download worker state ──────────────────────────────────── */
typedef struct {
    uint64_t collection_id;
    char  url[2048];
} ArtworkJob;

typedef struct {
    TaskHandle_t      task_handle;
    SemaphoreHandle_t sem;
    _Atomic bool     running;
    _Atomic bool     busy;          /* true while the worker owns `jobs` */
    ArtworkJob       *jobs;          /* batch being downloaded (owned by worker) */
    int               job_count;
} ArtworkCtx;

/* ── Controller private context ─────────────────────────────────────── */
typedef struct PodcastCtrlCtx {
    /* RSS feed bridge */
    char       feed_url[2048];
    rss_feed_t feed_result;
    _Atomic bool feed_pending, feed_done, feed_ok;
    podcast_key_t feed_channel_id;
    int        feed_offset;          /* pagination offset (0-indexed) */
    int        feed_limit;           /* pagination page size */
    podcast_key_t rss_blacklist[RSS_BLACKLIST_MAX];
    int64_t    rss_blacklist_at[RSS_BLACKLIST_MAX];  /* esp_timer_get_time() when blacklisted */
    int        rss_blacklist_count;
    SemaphoreHandle_t rss_sem;
    SemaphoreHandle_t rss_mutex;
    uint32_t feed_generation;
    uint64_t feed_collection_id;
    char feed_country[8];
    TaskHandle_t rss_task;
    _Atomic bool rss_running;
    /* Download worker */
    DownloadCtx dl;
    /* Artwork download worker */
    ArtworkCtx art;
    /* Sleep timer (player stop popup) */
    podcast_sleep_mode_t sleep_mode;     /* PODCAST_SLEEP_* */
    int           sleep_tracks_left;     /* BY_TRACKS: episodes remaining before stop */
    int64_t       sleep_deadline_us;     /* BY_TIME: absolute esp_timer deadline */
    bool          sleep_was_playing;     /* edge detection for natural end */
    lv_timer_t   *sleep_timer;           /* periodic owner-task poll */
    /* Auto-reconnect (mid-stream network failure) */
    int           auto_retry_count;      /* consecutive reconnect attempts */
    int64_t       auto_retry_at_us;      /* last attempt (backoff) */
    int64_t       auto_retry_ok_since_us;/* when the current stream began playing */
} PodcastCtrlCtx;

static _Atomic bool s_storage_suspended;
static bool s_downloads_were_paused;
static bool s_storage_reload_pending;
static int64_t s_storage_reload_retry_us;

extern PodcastApp g_podcast_app;

/* Helper: get ctx from app */
static inline PodcastCtrlCtx *ctl_ctx(struct PodcastApp *app) {
    return app && app->controller ? app->controller->ctx : NULL;
}

/* ── Helpers ──────────────────────────────────────────────────────────── */

static void s_strcpy(char *dst, const char *src, size_t sz) {
    if (sz > 0) { strncpy(dst, src ? src : "", sz - 1); dst[sz - 1] = '\0'; }
}

static void js_str(cJSON *obj, const char *key, char *dst, int max) {
    cJSON *item = cJSON_GetObjectItem(obj, key);
    if (item && item->type == cJSON_String && item->valuestring)
        s_strcpy(dst, item->valuestring, max);
    else dst[0] = '\0';
}

/* Apple Podcasts region — persisted in flash by the Settings → Country dropdown.
 * Read per request so a changed setting applies on the next fetch/refresh. */
static void podcast_country(char *out, int sz) {
    flash_get_str("podcast", "country", out, (size_t)sz, "cn");
}

/* ── Genre → category mapping (English + Chinese) ──────────────────────── */

static channel_category_t map_genre(const char *genre)
{
    if (!genre || !genre[0]) return CHANNEL_CATEGORY_OTHERS;

    /* English keywords */
    if (strstr(genre, "News") || strstr(genre, "Society") ||
        strstr(genre, "Politics"))
        return CHANNEL_CATEGORY_NEWS_SOCIETY;
    if (strstr(genre, "Business") || strstr(genre, "Technology") ||
        strstr(genre, "Tech") || strstr(genre, "Science"))
        return CHANNEL_CATEGORY_BUSINESS_TECH;
    if (strstr(genre, "Arts") || strstr(genre, "History") ||
        strstr(genre, "Music") || strstr(genre, "Fiction") ||
        strstr(genre, "Books") || strstr(genre, "Literature"))
        return CHANNEL_CATEGORY_ARTS_HISTORY;
    if (strstr(genre, "Comedy") || strstr(genre, "Health") ||
        strstr(genre, "Fitness") || strstr(genre, "Leisure") ||
        strstr(genre, "Hobbies") || strstr(genre, "Home"))
        return CHANNEL_CATEGORY_COMEDY_LIFE;
    if (strstr(genre, "True Crime") || strstr(genre, "Crime") ||
        strstr(genre, "Education") || strstr(genre, "Courses") ||
        strstr(genre, "Religion") || strstr(genre, "Spirituality"))
        return CHANNEL_CATEGORY_CRIME_EDU;

    /* Chinese keywords — Apple CN API returns Chinese genre names */
    if (strstr(genre, "新闻") || strstr(genre, "社会") || strstr(genre, "政治"))
        return CHANNEL_CATEGORY_NEWS_SOCIETY;
    if (strstr(genre, "商务") || strstr(genre, "科技") || strstr(genre, "科学"))
        return CHANNEL_CATEGORY_BUSINESS_TECH;
    if (strstr(genre, "艺术") || strstr(genre, "历史") || strstr(genre, "音乐") ||
        strstr(genre, "小说") || strstr(genre, "文学"))
        return CHANNEL_CATEGORY_ARTS_HISTORY;
    if (strstr(genre, "喜剧") || strstr(genre, "健康") || strstr(genre, "休闲"))
        return CHANNEL_CATEGORY_COMEDY_LIFE;
    if (strstr(genre, "犯罪") || strstr(genre, "教育") || strstr(genre, "宗教"))
        return CHANNEL_CATEGORY_CRIME_EDU;

    return CHANNEL_CATEGORY_OTHERS;
}

/* ── RSS fetch bridge ────────────────────────────────────────────────── */

static bool rss_is_blacklisted(PodcastCtrlCtx *ctx, podcast_key_t channel_id) {
    for (int i = 0; i < ctx->rss_blacklist_count; i++) {
        if (!podcast_key_equal(ctx->rss_blacklist[i], channel_id)) continue;
        if (esp_timer_get_time() - ctx->rss_blacklist_at[i] < RSS_BLACKLIST_TTL_US)
            return true;
        /* Cooldown expired — drop the stale entry so the next tap retries. */
        ctx->rss_blacklist[i]     = ctx->rss_blacklist[ctx->rss_blacklist_count - 1];
        ctx->rss_blacklist_at[i]  = ctx->rss_blacklist_at[ctx->rss_blacklist_count - 1];
        ctx->rss_blacklist_count--;
        return false;
    }
    return false;
}

static void rss_blacklist_add(PodcastCtrlCtx *ctx, podcast_key_t channel_id) {
    for (int i = 0; i < ctx->rss_blacklist_count; i++) {
        if (podcast_key_equal(ctx->rss_blacklist[i], channel_id)) {
            ctx->rss_blacklist_at[i] = esp_timer_get_time();  /* refresh cooldown */
            return;
        }
    }
    if (ctx->rss_blacklist_count >= RSS_BLACKLIST_MAX) return;
    ctx->rss_blacklist[ctx->rss_blacklist_count]     = channel_id;
    ctx->rss_blacklist_at[ctx->rss_blacklist_count]  = esp_timer_get_time();
    ctx->rss_blacklist_count++;
    ESP_LOGW(TAG, "Channel %s blacklisted (RSS unreachable)", channel_id.text);
}

bool g_rss_done(void) {
    PodcastCtrlCtx *ctx = ctl_ctx(&g_podcast_app);
    return ctx ? ctx->feed_done : false;
}
bool g_rss_ok(void) {
    PodcastCtrlCtx *ctx = ctl_ctx(&g_podcast_app);
    return ctx ? ctx->feed_ok : false;
}
rss_feed_t *g_rss_result(void) {
    PodcastCtrlCtx *ctx = ctl_ctx(&g_podcast_app);
    return ctx ? &ctx->feed_result : NULL;
}
podcast_key_t g_rss_channel_id(void) {
    PodcastCtrlCtx *ctx = ctl_ctx(&g_podcast_app);
    return ctx ? ctx->feed_channel_id : PODCAST_KEY_NONE;
}

void controller_rss_reparse(int offset, int limit) {
    PodcastCtrlCtx *ctx = ctl_ctx(&g_podcast_app);
    if (!ctx) return;
    xSemaphoreTake(ctx->rss_mutex, portMAX_DELAY);
    ctx->feed_offset = offset;
    ctx->feed_limit  = limit;
    ctx->feed_done = false; ctx->feed_ok = false;
    ++ctx->feed_generation;
    ctx->feed_pending = true;
    xSemaphoreGive(ctx->rss_mutex);
    if (ctx->rss_sem) xSemaphoreGive(ctx->rss_sem);
}

/* ── WiFi event listener — updates podcast model net_state ──────────── */

static void dl_resume_pending(PodcastApp *app);
static void dl_worker_start(PodcastApp *app);
static void rss_worker_task(void *arg) {
    PodcastCtrlCtx *c = (PodcastCtrlCtx *)arg;
    while (__atomic_load_n(&c->rss_running, __ATOMIC_ACQUIRE)) {
        xSemaphoreTake(c->rss_sem, pdMS_TO_TICKS(1000));
        if (c->rss_running && c->feed_pending) controller_process_rss();
    }
    __atomic_store_n(&c->rss_task, NULL, __ATOMIC_RELEASE);
    vTaskDelete(NULL);
}

/* ── Artwork download worker ─────────────────────────────────────────── */

static void artwork_worker_task(void *arg) {
    PodcastCtrlCtx *c = (PodcastCtrlCtx *)arg;
    while (__atomic_load_n(&c->art.running, __ATOMIC_ACQUIRE)) {
        if (xSemaphoreTake(c->art.sem, portMAX_DELAY) == pdTRUE && c->art.running) {
            ArtworkJob *jobs = c->art.jobs;
            int n = c->art.job_count;
            int ok = 0;
            ESP_LOGI(TAG, "artwork worker: downloading %d images", n);
            for (int i = 0; i < n; i++) {
                /* App exiting (deinit cleared art.running): stop scheduling
                 * more downloads so this worker unwinds promptly instead of
                 * churning through the whole batch. */
                if (!c->art.running) break;
                if (cache_artwork_download(jobs[i].collection_id, jobs[i].url))
                    ok++;
            }
            ESP_LOGI(TAG, "artwork worker: done %d/%d", ok, n);
            free(jobs);
            c->art.jobs = NULL;
            c->art.job_count = 0;
            c->art.busy = false;
            app_event_fire(APP_EVENT_ARTWORK_READY, NULL);
        }
    }
    __atomic_store_n(&c->art.task_handle, NULL, __ATOMIC_RELEASE);
    vTaskDelete(NULL);
}

/* Queue the current network channels' artwork for background download.
 * Runs on the LVGL thread after a chart import; the worker owns the batch
 * (snapshot of collection_id + artwork_url), so the model may be re-imported
 * underneath without use-after-free. */
static void artwork_schedule_download(struct PodcastApp *app) {
    PodcastCtrlCtx *ctx = ctl_ctx(app);
    if (!ctx) { ESP_LOGW(TAG, "artwork: no ctl ctx"); return; }
    if (!ctx->art.running) { ESP_LOGW(TAG, "artwork: worker not running"); return; }
    if (ctx->art.busy) { ESP_LOGI(TAG, "artwork: worker busy, skip"); return; }
    if (!app->model || app->model->network_channel_count <= 0) {
        ESP_LOGW(TAG, "artwork: no network channels"); return;
    }

    int count = app->model->network_channel_count;
    ArtworkJob *jobs = heap_caps_calloc(count, sizeof(ArtworkJob), MALLOC_CAP_SPIRAM);
    if (!jobs) { ESP_LOGE(TAG, "artwork: jobs alloc failed (%d)", count); return; }

    int n = 0;
    for (int i = 0; i < count; i++) {
        Channel *ch = &app->model->network_channels[i];
        if (!ch->artwork_url[0]) continue;
        if (cache_artwork_exists(ch->collection_id)) continue;
        jobs[n].collection_id = ch->collection_id;
        snprintf(jobs[n].url, sizeof(jobs[n].url), "%s", ch->artwork_url);
        n++;
    }

    ESP_LOGI(TAG, "artwork: scheduling %d downloads (from %d channels)", n, count);
    if (n == 0) { free(jobs); return; }

    ctx->art.jobs = jobs;
    ctx->art.job_count = n;
    ctx->art.busy = true;
    xSemaphoreGive(ctx->art.sem);
}

static void on_wifi_event(app_event_t event, const void *data)
{
    (void)data;
    if (g_podcast_app.stopping) return;
    if (event == APP_EVENT_WIFI_DISCONNECTED) {
        podcast_model_set_net_state(&g_podcast_app, NET_STATE_OFFLINE, NULL);
    } else if (event == APP_EVENT_WIFI_CONNECTED) {
        /* WiFi back — resume any pending downloads that survived a reboot */
        dl_resume_pending(&g_podcast_app);
    } else if (event == APP_EVENT_KEY_PLAY_PAUSE) {
        podcast_controller_toggle_play_pause(&g_podcast_app);
    } else if (event == APP_EVENT_KEY_NEXT_TRACK) {
        podcast_controller_play_next(&g_podcast_app);
    } else if (event == APP_EVENT_KEY_PREV_TRACK) {
        podcast_controller_play_prev(&g_podcast_app);
    } else if (event == APP_EVENT_COUNTRY_CHANGED) {
        /* Region changed — the chart cache is keyed without country and lives
         * 15 min, so drop it and reset to IDLE; the network page re-fetches on
         * next open (podcast_country() reads the fresh NVS value). */
        cache_purge(CACHE_CHART);
        podcast_model_set_net_state(&g_podcast_app, NET_STATE_IDLE, NULL);
    }
}

/* ── Lifecycle ────────────────────────────────────────────────────────── */

/* Auto power-off safety gate: allow shutdown only when nothing is playing
 * (headphone and speaker share the same ADF pipeline, so one check covers both)
 * and no download is queued or in flight. Registered with sleep_monitor by
 * podcast_controller_init. */
static bool ctl_auto_power_off_allowed(void)
{
    if (s_storage_suspended) return false;
    if (audio_player_is_playing()) return false;

    PodcastApp *app = &g_podcast_app;
    if (!app || !app->model) return true;
    for (int i = 0; i < app->model->download_task_count; i++) {
        download_status_t s = app->model->download_tasks[i].status;
        if (s == DOWNLOAD_STATUS_PENDING || s == DOWNLOAD_STATUS_DOWNLOADING)
            return false;
    }
    return true;
}

/* USB ownership pauses workers without losing the user's download pause state. */

void podcast_controller_suspend_storage(void)
{
    if (s_storage_suspended) return;
    PodcastCtrlCtx *ctx = ctl_ctx(&g_podcast_app);
    s_downloads_were_paused = ctx && ctx->dl.user_paused;
    s_storage_suspended = true;
    if (ctx) ctx->dl.user_paused = true;
}

void podcast_controller_restore_storage(void)
{
    /* Keep downloads parked until their previous operation has unwound and
     * the newly mounted card has supplied a fresh working set. */
    playback_reset();
    play_history_reset();
    s_storage_reload_retry_us = 0;
    s_storage_reload_pending = true;
}

void podcast_controller_init(struct PodcastApp *app) {
    if (!app) return;
    app->controller = (PodcastController *)calloc(1, sizeof(PodcastController));
    if (!app->controller) { ESP_LOGE(TAG, "controller OOM"); return; }

    /* Allocate private context — all mutable state lives here, freed on deinit */
    PodcastCtrlCtx *ctx = (PodcastCtrlCtx *)calloc(1, sizeof(PodcastCtrlCtx));
    if (!ctx) { free(app->controller); app->controller = NULL; ESP_LOGE(TAG, "controller ctx OOM"); return; }
    ctx->dl.current_task_id = -1;
    ctx->rss_running = true;
    ctx->rss_sem = xSemaphoreCreateCounting(8, 0);
    ctx->rss_mutex = xSemaphoreCreateMutex();
    if (!ctx->rss_sem || !ctx->rss_mutex) {
        if (ctx->rss_sem) vSemaphoreDelete(ctx->rss_sem);
        if (ctx->rss_mutex) vSemaphoreDelete(ctx->rss_mutex);
        free(ctx); free(app->controller); app->controller = NULL; return;
    }
    app->controller->ctx = ctx;

    if (xTaskCreatePinnedToCore(rss_worker_task, "podcast_rss", 8192, ctx, 4, &ctx->rss_task, 1) != pdPASS) {
        vSemaphoreDelete(ctx->rss_sem); vSemaphoreDelete(ctx->rss_mutex); free(ctx); free(app->controller); app->controller = NULL; return;
    }

    /* Artwork download worker (best-effort): fetches chart artwork to the SD
     * cache in the background so the network list never blocks the LVGL thread.
     * If it fails to start, cards fall back to the solid-color placeholder. */
    ctx->art.sem = xSemaphoreCreateCounting(8, 0);
    ctx->art.running = true;
    if (ctx->art.sem &&
        xTaskCreatePinnedToCore(artwork_worker_task, "podcast_art", 10240, ctx, 4,
                                &ctx->art.task_handle, 1) == pdPASS) {
        ctx->art.running = true;
    } else {
        if (ctx->art.sem) { vSemaphoreDelete(ctx->art.sem); ctx->art.sem = NULL; }
        ctx->art.running = false;
        ESP_LOGW(TAG, "artwork worker init failed — artwork stays placeholder");
    }

    backend_init();
    app_event_register(on_wifi_event);

    /* Auto power-off must not fire while playback or a download is active. */
    sleep_monitor_set_power_off_check(ctl_auto_power_off_allowed);

    /* Periodic owner-task poll: drives the stop-popup sleep timer and the
     * natural-end detection (auto-advance / stop) independent of the player page. */
    ctx->sleep_timer = lv_timer_create(ctl_sleep_timer_cb, 500, NULL);
}

bool podcast_controller_deinit(struct PodcastApp *app) {
    if (!app || !app->controller) return true;
    PodcastCtrlCtx *ctx = app->controller->ctx;
    app_event_unregister(on_wifi_event);
    http_client_cancel_pending();
    if (ctx) {
        if (ctx->sleep_timer) { lv_timer_delete(ctx->sleep_timer); ctx->sleep_timer = NULL; }
        __atomic_store_n(&ctx->rss_running, false, __ATOMIC_RELEASE);
        __atomic_store_n(&ctx->dl.running, false, __ATOMIC_RELEASE);
        __atomic_store_n(&ctx->art.running, false, __ATOMIC_RELEASE);
        ctx->dl.abort_current = true;
        if (ctx->rss_sem) xSemaphoreGive(ctx->rss_sem);
        if (ctx->dl.sem) xSemaphoreGive(ctx->dl.sem);
        if (ctx->art.sem) xSemaphoreGive(ctx->art.sem);
        /* Workers publish NULL only after their last context/resource access. */
        if (__atomic_load_n(&ctx->rss_task, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&ctx->dl.task_handle, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&ctx->art.task_handle, __ATOMIC_ACQUIRE)) return false;
        if (ctx->rss_sem) vSemaphoreDelete(ctx->rss_sem);
        if (ctx->rss_mutex) vSemaphoreDelete(ctx->rss_mutex);
        if (ctx->dl.sem) vSemaphoreDelete(ctx->dl.sem);
        if (ctx->art.sem) vSemaphoreDelete(ctx->art.sem);
        free(ctx->art.jobs);
        free(ctx);
    }
    backend_deinit();
    sleep_monitor_set_power_off_check(NULL);
    free(app->controller);
    app->controller = NULL;
    return true;
}

/* ── Network load ────────────────────────────────────────────────────── */

/* ── Network content loading ──────────────────────────────────────────── */
/* Data is pre-loaded at app startup (podcast_app_start).
 * This function only checks WiFi — the actual fetch is in app.c. */

bool podcast_controller_load_network_content(struct PodcastApp *app) {
    if (!app || !app->controller || !hal_wifi_is_connected()) {
        if (app) podcast_model_set_net_state(app, NET_STATE_OFFLINE, NULL);
        return false;
    }
    return true;
}

/* Apple Podcasts genre IDs mapped to our categories (primary genre per cat). */
static int category_to_genre_id(channel_category_t cat) {
    switch (cat) {
        case CHANNEL_CATEGORY_NEWS_SOCIETY:   return 1310;  /* News */
        case CHANNEL_CATEGORY_BUSINESS_TECH:  return 1316;  /* Technology */
        case CHANNEL_CATEGORY_ARTS_HISTORY:   return 1301;  /* Arts */
        case CHANNEL_CATEGORY_COMEDY_LIFE:    return 1325;  /* Leisure */
        case CHANNEL_CATEGORY_CRIME_EDU:      return 1304;  /* Education */
        default:                              return 0;
    }
}

bool podcast_controller_fetch_chart(struct PodcastApp *app)
{
    return podcast_controller_fetch_chart_by_category(app, CHANNEL_CATEGORY_COUNT);
}

bool podcast_controller_fetch_chart_by_category(struct PodcastApp *app, int cat)
{
    bk_channel_t *bk = NULL;
    int count = 0;

    char cc[8]; podcast_country(cc, sizeof(cc));
    int genre_id = (cat >= 0 && cat < CHANNEL_CATEGORY_COUNT)
                   ? category_to_genre_id((channel_category_t)cat) : 0;

    count = backend_fetch_chart(&bk, cc, 50, genre_id);

    if (count <= 0) {
        podcast_model_set_net_state(app, NET_STATE_ERROR,
            hal_wifi_is_connected() ? tr(STR_SERVER_UNREACHABLE) : tr(STR_NO_NETWORK_CONNECTION));
        ESP_LOGW(TAG, "fetch_chart: 0 channels (genre=%d)", genre_id);
        return false;
    }

    /* Convert bk_channel_t → Channel, import into model */
    Channel *channels = (Channel *)heap_caps_calloc(count, sizeof(Channel), MALLOC_CAP_SPIRAM);
    if (!channels) {
        ESP_LOGE(TAG, "fetch_chart: alloc %d channels (%u bytes) FAILED",
                 count, (unsigned)(count * sizeof(Channel)));
        free(bk);
        podcast_model_set_net_state(app, NET_STATE_ERROR,
            tr(STR_MEMORY_ALLOC_FAILED));
        return false;
    }

    for (int i = 0; i < count; i++) {
        Channel *c = &channels[i];
        bk_channel_t *b = &bk[i];
        c->id = podcast_key_apple(b->collection_id);
        c->collection_id = b->collection_id;
        snprintf(c->title, sizeof(c->title), "%s", b->title);
        snprintf(c->artist, sizeof(c->artist), "%s", b->artist);
        snprintf(c->feed_url, sizeof(c->feed_url), "%s", b->feed_url);
        snprintf(c->artwork_url, sizeof(c->artwork_url), "%s", b->artwork_url);
        snprintf(c->genre, sizeof(c->genre), "%s", b->genre);
        c->episode_count = b->episode_count;
        c->category = map_genre(c->genre);
        c->downloaded = false;
        c->card_color = 0xE91E63 + (i * 0x12345) % 0x1000000;
        /* Extract date portion from ISO 8601 release_date */
        if (b->release_date[0]) {
            const char *t = strchr(b->release_date, 'T');
            int n = t ? (int)(t - b->release_date) : (int)strlen(b->release_date);
            if (n >= (int)sizeof(c->upload_time)) n = (int)sizeof(c->upload_time) - 1;
            memcpy(c->upload_time, b->release_date, n);
            c->upload_time[n] = '\0';
        }
    }
    free(bk);

    podcast_model_import_channels(app, channels, count);
    podcast_model_set_net_state(app, NET_STATE_READY, NULL);
    ESP_LOGI(TAG, "Loaded %d channels", count);

    /* Queue artwork for background download — non-blocking. The worker task
     * fetches them to the SD cache and fires APP_EVENT_ARTWORK_READY when done.
     * `channels` is owned by the model now (import_channels stores the pointer);
     * do NOT free it here — model_deinit handles cleanup. */
    artwork_schedule_download(app);

    return true;
}

bool podcast_controller_load_more_channels(struct PodcastApp *app, channel_category_t cat)
{ return podcast_model_load_more_network_channels(app, cat); }

/* ── Search ──────────────────────────────────────────────────────────── */

bool podcast_controller_search(struct PodcastApp *app, const char *q) {
    if (!app || !q || !q[0]) return false;
    podcast_model_add_search_history(app, q);
    char cc[8]; podcast_country(cc, sizeof(cc));
    bk_channel_t *bk = NULL; int n = backend_search_podcasts_sync(&bk, q, cc, 20);
    if (!bk || n <= 0) { podcast_model_clear_search_results(app); return false; }
    Channel *ch = (Channel *)heap_caps_calloc(n, sizeof(Channel), MALLOC_CAP_SPIRAM);
    if (!ch) { free(bk); podcast_model_clear_search_results(app); return false; }
    for (int i = 0; i < n; i++) {
        ch[i].id = podcast_key_apple(bk[i].collection_id); ch[i].collection_id = bk[i].collection_id;
        s_strcpy(ch[i].title, bk[i].title, sizeof(ch[i].title));
        s_strcpy(ch[i].artist, bk[i].artist, sizeof(ch[i].artist));
        s_strcpy(ch[i].feed_url, bk[i].feed_url, sizeof(ch[i].feed_url));
    }
    free(bk);
    podcast_model_set_search_results(app, ch, n, NULL, 0, q);
    return true;
}

/* ── Channel episodes ────────────────────────────────────────────────── */

bool podcast_controller_fetch_channel_episodes(struct PodcastApp *app, podcast_key_t cid)
{
    PodcastCtrlCtx *ctx = ctl_ctx(app);
    const Channel *channel = podcast_model_get_channel_by_id(app, cid);
    if (!ctx || !channel) return false;
    xSemaphoreTake(ctx->rss_mutex, portMAX_DELAY);
    ++ctx->feed_generation;
    ctx->feed_channel_id = cid;
    ctx->feed_collection_id = channel->collection_id;
    podcast_country(ctx->feed_country, sizeof(ctx->feed_country));
    ctx->feed_done = false; ctx->feed_ok = false; ctx->feed_pending = false;
    if (rss_is_blacklisted(ctx, cid)) {
        memset(&ctx->feed_result, 0, sizeof(ctx->feed_result));
        s_strcpy(ctx->feed_result.error, tr(STR_FEED_BLACKLISTED), sizeof(ctx->feed_result.error));
        ctx->feed_done = true;
    } else {
        s_strcpy(ctx->feed_url, channel->feed_url, sizeof(ctx->feed_url));
        ctx->feed_offset = 0; ctx->feed_limit = EPISODES_PER_PAGE;
        ctx->feed_pending = true;
    }
    bool pending = ctx->feed_pending;
    xSemaphoreGive(ctx->rss_mutex);
    if (pending && ctx->rss_sem) xSemaphoreGive(ctx->rss_sem);
    return true;
}

void controller_process_rss(void)
{
    PodcastCtrlCtx *ctx = ctl_ctx(&g_podcast_app);
    if (!ctx) return;
    /* Never look up model arrays from the network worker. The request owns all
     * inputs and its output until a generation-checked publication. */
    struct rss_request_work {
        uint32_t generation;
        podcast_key_t channel;
        uint64_t collection;
        int offset, limit;
        char country[8], feed_url[2048], url[2560];
        rss_feed_t result;
    } *work = calloc(1, sizeof(*work));
    if (!work) return; /* pending remains set; timed worker retry */
    xSemaphoreTake(ctx->rss_mutex, portMAX_DELAY);
    if (!ctx->feed_pending) { xSemaphoreGive(ctx->rss_mutex); free(work); return; }
    work->generation = ctx->feed_generation;
    work->channel = ctx->feed_channel_id; work->collection = ctx->feed_collection_id;
    work->offset = ctx->feed_offset; work->limit = ctx->feed_limit;
    memcpy(work->country, ctx->feed_country, sizeof(work->country));
    memcpy(work->feed_url, ctx->feed_url, sizeof(work->feed_url));
    ctx->feed_pending = false;
    xSemaphoreGive(ctx->rss_mutex);
    bool ok = false;
    if (!work->feed_url[0] && work->collection) {
        bk_channel_t *channels = NULL;
        int n = backend_lookup_batch_sync(&work->collection, 1, work->country, &channels);
        for (int i = 0; i < n; ++i)
            if (channels[i].collection_id == work->collection)
                s_strcpy(work->feed_url, channels[i].feed_url, sizeof(work->feed_url));
        free(channels);
    }
    if (work->feed_url[0]) {
        int w = snprintf(work->url, sizeof(work->url), "%s/api/episodes?feed_url=", PODCAST_SERVER);
        const char *p = work->feed_url;
        for (; *p && w < (int)sizeof(work->url) - 4; ++p) {
            unsigned char c = (unsigned char)*p;
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                (c >= '0' && c <= '9') || strchr("-_.~", c)) work->url[w++] = (char)c;
            else w += snprintf(work->url + w, sizeof(work->url) - w, "%%%02X", c);
        }
        if (!*p && sizeof(work->url) - (size_t)w > 96) {
            snprintf(work->url + w, sizeof(work->url) - w, "&collection_id=%" PRIu64 "&offset=%d&limit=%d",
                     work->collection, work->offset, work->limit);
            int status = 0, length = 0;
            char *body = http_get_sync_timeout(work->url, &status, &length, 30000);
            cJSON *root = body ? cJSON_Parse(body) : NULL;
            cJSON *episodes = root ? cJSON_GetObjectItemCaseSensitive(root, "episodes") : NULL;
            ok = status == 200 && cJSON_IsArray(episodes);
            if (ok) {
                int n = cJSON_GetArraySize(episodes);
                if (n > RSS_MAX_EPISODES) n = RSS_MAX_EPISODES;
                for (int i = 0; ok && i < n; ++i) {
                    cJSON *item = cJSON_GetArrayItem(episodes, i);
                    rss_episode_t *e = &work->result.episodes[i];
                    cJSON *guid = cJSON_GetObjectItemCaseSensitive(item, "guid");
                    cJSON *url = cJSON_GetObjectItemCaseSensitive(item, "audio_url");
                    const char *audio = cJSON_IsString(url) ? url->valuestring : "";
                    e->id = podcast_key_episode(work->channel, cJSON_IsString(guid) ? guid->valuestring : NULL, audio);
                    ok = podcast_key_valid(e->id) && audio[0] && strlen(audio) < sizeof(e->audio_url);
                    js_str(item, "title", e->title, sizeof(e->title));
                    js_str(item, "audio_url", e->audio_url, sizeof(e->audio_url));
                    js_str(item, "published", e->pub_date, sizeof(e->pub_date));
                    js_str(item, "duration", e->duration, sizeof(e->duration));
                }
                work->result.episode_count = n;
                cJSON *total = cJSON_GetObjectItemCaseSensitive(root, "total");
                work->result.total_episodes = cJSON_IsNumber(total) ? total->valueint : n;
            }
            if (!ok && root) js_str(root, "error", work->result.error, sizeof(work->result.error));
            cJSON_Delete(root);
            http_free_response_body(body);
        }
    }
    if (!ok && !work->result.error[0])
        s_strcpy(work->result.error, tr(STR_SERVER_ERROR), sizeof(work->result.error));
    xSemaphoreTake(ctx->rss_mutex, portMAX_DELAY);
    if (ctx->rss_running && work->generation == ctx->feed_generation) {
        ctx->feed_result = work->result;
        ctx->feed_ok = ok;
        if (!ok) rss_blacklist_add(ctx, work->channel);
        ctx->feed_done = true;
    }
    xSemaphoreGive(ctx->rss_mutex);
    free(work);
}

/* ── Download worker ────────────────────────────────────────────────────── */

#define DL_BASE_PATH    PODCAST_AUDIO_DIR
#define DL_MAX_ATTEMPTS 3

/* NOTE: the download worker (CPU1) reads/writes model->download_tasks directly —
 * download_tasks (loaded from the task_store files) is the single source of
 * truth, so no separate worker queue is kept. The worker only touches task
 * fields by task_id and copies url/path to local scratch before the (lock-free)
 * transfer, so structural mutations on CPU0 (create/delete) don't corrupt an
 * in-flight download. This matches the codebase's existing lock-free stance. */

/* Find model array index by persistent task_id. Returns -1 if not found. */
static int dl_find_index(PodcastModel *m, int task_id) {
    for (int i = 0; i < m->download_task_count; i++)
        if (m->download_tasks[i].id == task_id) return i;
    return -1;
}

static bool dl_set_status(PodcastApp *app, int task_id, download_status_t status, int progress) {
    if (!app || !app->model) return false;
    podcast_model_download_lock(app);
    int idx = dl_find_index(app->model, task_id);
    if (idx >= 0) { app->model->download_tasks[idx].status = status; app->model->download_tasks[idx].progress = progress; }
    podcast_model_download_unlock(app);
    return idx >= 0;
}

/* Transient "finalizing" flag (never persisted). The HTTP bytes are fully
 * received, so the worker flips this on while it remuxes MP4→ADTS to disk — a
 * full-file read+write that otherwise leaves the task frozen at "100%" with no
 * indication. The download page renders it as finalizing instead of a dead 100%. */
static void dl_set_finalizing(PodcastApp *app, int task_id, bool on) {
    if (!app || !app->model) return;
    podcast_model_download_lock(app);
    int idx = dl_find_index(app->model, task_id);
    if (idx >= 0) app->model->download_tasks[idx].finalizing = on;
    podcast_model_download_unlock(app);
}

/* Callback context — set by the worker before http_download_to_file.
 * Must be static: dl_progress_cb signature is fixed by hal.h. */
static DownloadCtx *g_dl_cb_ctx = NULL;

static bool dl_progress_cb(int bytes_done, int total_bytes, int speed_bps)
{
    DownloadCtx *dl = g_dl_cb_ctx;
    if (!dl) return true;
    /* Called every 8 KB chunk now (http_download_to_file checks cancel each
     * chunk). speed_bps is only valid at the 500ms window boundary — keep the
     * last real reading so the UI rate doesn't flicker to 0 in between. */
    if (speed_bps > 0) {
        dl->speed_bps = speed_bps;
        dl->avg_bps = dl->avg_bps > 0 ? (dl->avg_bps * 3 + speed_bps) / 4
                                      : speed_bps;
    }

    if (total_bytes > 0) {
        int rem = total_bytes - bytes_done;
        dl->cur_remaining = rem > 0 ? rem : 0;

        PodcastModel *m = g_podcast_app.model;
        podcast_model_download_lock(&g_podcast_app);
        int idx = m ? dl_find_index(m, dl->current_task_id) : -1;
        if (idx >= 0) {
            DownloadTask *t = &m->download_tasks[idx];
            /* Live % — RAM only; persisted at completion, not every 500ms tick
             * (an SD write per tick would thrash the card). */
            int pct = (int)((int64_t)bytes_done * 100 / total_bytes);
            t->progress = pct > 100 ? 100 : pct;   /* a proxy may under-declare
                 * Content-Length and stream more; never show >100% */
            /* Learn bytes-per-audio-second to size queued (not-yet-open) tasks. */
            if (t->duration_sec > 0) {
                int r = total_bytes / t->duration_sec;
                dl->bytes_per_audio_sec = dl->bytes_per_audio_sec > 0
                    ? (dl->bytes_per_audio_sec * 3 + r) / 4 : r;
            }
        }
        podcast_model_download_unlock(&g_podcast_app);
    } else {
        dl->cur_remaining = 0;   /* chunked / size unknown → ETA falls back to estimate */
    }

    if (!dl->running || dl->abort_current) return false;   /* stop/cancel */
    if (s_storage_suspended || dl->user_paused) return false;   /* user pause — abort the in-flight transfer */
    /* Yield to playback: a playing track holds WiFi + CPU. Abort the transfer
     * (the partial file is kept, so it resumes via Range once playback ends). */
    if (audio_player_is_playing()) {
        dl->yield_to_audio = true;
        return false;
    }
    return true;
}

/* Pick the next PENDING task: copy the fields the transfer needs into caller
 * buffers and mark it DOWNLOADING. Returns the task_id, or -1 if none pending. */
static int dl_take_next_pending(PodcastApp *app, char *url, int url_sz,
                                char *path, int path_sz)
{
    PodcastModel *m = app->model;
    if (!m) return -1;
    podcast_model_download_lock(app);
    int best = -1;
    for (int i = 0; i < m->download_task_count; ++i) {
        DownloadTask *t = &m->download_tasks[i];
        if (t->status == DOWNLOAD_STATUS_PENDING && t->audio_url[0] && t->file_path[0] &&
            (best < 0 || t->id < m->download_tasks[best].id)) best = i;
    }
    if (best >= 0) {
        DownloadTask *t = &m->download_tasks[best];
        snprintf(url,  url_sz,  "%s", t->audio_url);
        snprintf(path, path_sz, "%s", t->file_path);
        int id = t->id;
        t->status   = DOWNLOAD_STATUS_DOWNLOADING;
        t->progress = 0;
        /* Publish the claim before cancellation can observe this task. Never
         * clear abort_current later: the owner may cancel during checkpoint I/O. */
        PodcastCtrlCtx *ctx = ctl_ctx(app);
        ctx->dl.current_task_id = id;
        ctx->dl.abort_current = false;
        ctx->dl.yield_to_audio = false;
        ctx->dl.active = true;
        podcast_model_download_unlock(app);
        task_store_update(app, id);
        return id;
    }
    podcast_model_download_unlock(app);
    return -1;
}

static bool dl_keep_running(void *arg)
{
    PodcastCtrlCtx *ctx = arg;
    /* Remux/copy is CPU + SD heavy; yield to playback just like the transfer. */
    if (audio_player_is_playing())
        ctx->dl.yield_to_audio = true;
    return ctx->dl.running && !ctx->dl.abort_current &&
           !ctx->dl.user_paused && !s_storage_suspended &&
           !ctx->dl.yield_to_audio;
}

static void dl_worker_task(void *arg)
{
    PodcastApp *app = (PodcastApp *)arg;
    PodcastCtrlCtx *ctx = ctl_ctx(app);
    if (!ctx) { vTaskDelete(NULL); return; }
    /* Static scratch — only the worker touches these, one transfer at a time.
     * Kept off the 10KB stack (url 1KB + path 0.5KB). */
    static char s_url[1024];
    static char s_path[512];

    while (__atomic_load_n(&ctx->dl.running, __ATOMIC_ACQUIRE)) {
        xSemaphoreTake(ctx->dl.sem, pdMS_TO_TICKS(5000));
        if (!s_storage_suspended) task_store_retry_dirty(app);

        /* Drain all PENDING tasks this wake (serial — one transfer at a time).
         * dl_take_next_pending re-scans the model each iteration, so a task
         * added mid-drain is picked up here too. */
        while (__atomic_load_n(&ctx->dl.running, __ATOMIC_ACQUIRE)) {
            ctx->dl.active = false;
            ctx->dl.current_task_id = -1;
            PodcastApp *app = &g_podcast_app;
            if (!app || !app->model) break;

            /* User-requested pause — wait for resume signal */
            if (s_storage_suspended || ctx->dl.user_paused) {
                ctx->dl.parked = true;
                xSemaphoreTake(ctx->dl.sem, pdMS_TO_TICKS(2000));
                continue;
            }
            ctx->dl.parked = false;

            /* Yield to playback: park the worker (start no new transfer) while a
             * track is playing, then resume once it stops. The transfer/remux
             * callbacks above also abort mid-flight if playback starts while a
             * task is already running. */
            if (audio_player_is_playing()) {
                ctx->dl.yield_to_audio = true;
                xSemaphoreTake(ctx->dl.sem, pdMS_TO_TICKS(2000));
                continue;
            }

            int task_id = dl_take_next_pending(app, s_url, sizeof(s_url),
                                                     s_path, sizeof(s_path));
            if (task_id < 0) break;   /* nothing pending */

            /* Only the UI owner may inspect/destroy the pipeline. A request is
             * rechecked there, so a concurrent resume is never torn down. */
            audio_player_request_release_paused();
            vTaskDelay(pdMS_TO_TICKS(20));

            audio_player_log_memory("before-download");
            ESP_LOGI(TAG, "dl: downloading task %d → %s", task_id, s_path);

            /* WiFi diagnostics: confirm the PS mode hasn't been reset to
             * MIN_MODEM (which collapses TCP download throughput to ~16 KB/s),
             * and record RSSI for throughput correlation. */
            {
                wifi_ps_type_t ps = WIFI_PS_NONE;
                wifi_ap_record_t ap;
                memset(&ap, 0, sizeof(ap));
                esp_wifi_get_ps(&ps);
                esp_wifi_sta_get_ap_info(&ap);
                const char *ps_name = ps == WIFI_PS_NONE ? "NONE"
                                    : ps == WIFI_PS_MIN_MODEM ? "MIN_MODEM"
                                    : ps == WIFI_PS_MAX_MODEM ? "MAX_MODEM" : "?";
                ESP_LOGI(TAG, "dl: WiFi PS=%d(%s) RSSI=%d",
                         (int)ps, ps_name, (int)ap.rssi);
            }

            /* Retry transient failures (connect abort, dropped socket) a few
             * times before marking FAILED — but stop immediately if the user
             * cancelled (ctx->dl.abort_current) or audio started (ctx->dl.yield_to_audio). */
            bool ok = false;
            /* Raw CDN bytes land in a scratch .m4a; the final seekable .aac is
             * produced by remuxing (or a raw copy for non-MP4 like MP3). */
            bool finalize = false;   /* a scratch .m4a must become the .aac */
            char s_scratch[512];
            dl_scratch_path(s_path, s_scratch, sizeof(s_scratch));

            /* A PENDING task can already have its full file on disk: a power
             * cut between the final byte and the COMPLETED status write leaves
             * the persisted state DOWNLOADING, which dl_resume_pending resets to
             * PENDING on boot. Resuming such a file asks for bytes=<size>-
             * (past EOF) → CDN 416 → proxy 502. Detect the finished .aac — or a
             * complete .m4a scratch whose remux never ran — up front and skip
             * the transfer instead of re-downloading the whole file. */
            if (library_file_complete(s_path)) {
                ESP_LOGI(TAG, "dl: task %d already complete on disk — marking done",
                         task_id);
                ok = true;                 /* final .aac is ready, nothing to do */
            } else if (library_file_complete(s_scratch)) {
                ESP_LOGI(TAG, "dl: task %d has a complete scratch — remuxing", task_id);
                finalize = true;           /* remux below, then mark done */
                ok = true;
            }
            g_dl_cb_ctx = &ctx->dl;
            for (int attempt = 1; attempt <= DL_MAX_ATTEMPTS && !ok && dl_keep_running(ctx); attempt++) {
                ok = http_download_to_file(s_url, s_scratch, dl_progress_cb);
                if (ok) finalize = true;
                if (ok || !dl_keep_running(ctx) || ctx->dl.yield_to_audio) break;
                if (attempt < DL_MAX_ATTEMPTS) {
                    ESP_LOGW(TAG, "dl: task %d attempt %d/%d failed — retrying",
                             task_id, attempt, DL_MAX_ATTEMPTS);
                    vTaskDelay(pdMS_TO_TICKS(2000));
                }
            }
            g_dl_cb_ctx             = NULL;

            ctx->dl.speed_bps       = 0;
            ctx->dl.cur_remaining   = 0;

            /* Re-find by id — the task may have been cancelled/deleted while the
             * transfer ran (its model entry is gone). */
            podcast_model_download_lock(app);
            int idx = dl_find_index(app->model, task_id);
            podcast_model_download_unlock(app);
            if (idx < 0) {
                /* Cancelled mid-flight: http keeps the partial on a soft abort
                 * (so pause/exit can resume), so remove it here. If the transfer
                 * finished just before the cancel landed, this also clears the
                 * now-orphaned file. */
                remove(s_path);
                remove(s_scratch);
                ESP_LOGI(TAG, "dl: task %d cancelled — file removed", task_id);
                continue;
            }

            /* Turn a complete scratch .m4a into the final seekable .aac: remux
             * MP4→ADTS, falling back to a raw copy when it isn't MP4 (e.g. an
             * MP3, already seekable and sniffed by the decoder). Flip the task
             * "finalizing" for the duration so the UI shows finalizing, not a dead
             * 100%, while the full-file remux streams out. */
            int remux_dur = 0;
            if (ok && finalize) {
                dl_set_finalizing(app, task_id, true);
                ok = mp4_remux_to_adts(s_scratch, s_path, &remux_dur, dl_keep_running, ctx) ||
                     (dl_keep_running(ctx) && mp4_copy_file(s_scratch, s_path, dl_keep_running, ctx));
                dl_set_finalizing(app, task_id, false);
                if (ok) remove(s_scratch);
                else ESP_LOGE(TAG, "dl: task %d remux/copy failed", task_id);
            }

            if (ok) {
                /* Publish the remux duration with the job and asset transaction. */
                if (remux_dur > 0) {
                    podcast_model_download_lock(app);
                    int di = dl_find_index(app->model, task_id);
                    if (di >= 0) app->model->download_tasks[di].duration_sec = remux_dur;
                    podcast_model_download_unlock(app);
                }
                if (!dl_set_status(app, task_id, DOWNLOAD_STATUS_COMPLETED, 100)) {
                    remove(s_path); remove(s_scratch);
                    continue;
                }
                task_store_update(app, task_id);   /* Persist completion and asset atomically. */
                ESP_LOGI(TAG, "dl: task %d OK", task_id);
            } else if (ctx->dl.yield_to_audio) {
                /* Paused for playback: keep PENDING (in RAM only — avoid an SD
                 * write while audio holds the memory) and stop draining. Resumes
                 * on the next re-scan after playback ends; on reboot dl_resume
                 * turns the persisted DOWNLOADING back into PENDING. The partial
                 * is kept, so the next attempt resumes via Range. */
                dl_set_status(app, task_id, DOWNLOAD_STATUS_PENDING, 0);
                ESP_LOGI(TAG, "dl: task %d paused for playback (will resume)", task_id);
                break;
            } else if (ctx->dl.user_paused) {
                /* User pressed Pause: keep the task PENDING and stop draining.
                 * The partial is kept, so resume continues via Range instead of
                 * re-downloading from the start. RAM-only status — the worker
                 * now parks until resume. */
                dl_set_status(app, task_id, DOWNLOAD_STATUS_PENDING, 0);
                ESP_LOGI(TAG, "dl: task %d paused by user (will resume)", task_id);
                break;
            } else if (ctx->dl.abort_current) {
                /* App is shutting down (exit) — not a real failure. Leave the
                 * task PENDING and persist it so it resumes on next launch.
                 * A user *cancel* never reaches here: cancel deletes the task
                 * from the model first, so the idx < 0 branch above handles it. */
                dl_set_status(app, task_id, DOWNLOAD_STATUS_PENDING, 0);
                task_store_update(app, task_id);
                ESP_LOGI(TAG, "dl: task %d aborted on exit — kept PENDING", task_id);
                break;
            } else {
                dl_set_status(app, task_id, DOWNLOAD_STATUS_FAILED, 0);
                task_store_update(app, task_id);
                ctx->dl.status_dirty = true;   /* nudge CPU0 to refresh the stats card */
                ESP_LOGW(TAG, "dl: task %d FAILED after %d attempts",
                         task_id, DL_MAX_ATTEMPTS);
            }
        }
    }
    ctx->dl.active = false;
    ctx->dl.current_task_id = -1;
    ctx->dl.running = false;
    __atomic_store_n(&ctx->dl.task_handle, NULL, __ATOMIC_RELEASE);
    vTaskDelete(NULL);
}

/* ── Resume pending downloads after reboot / WiFi reconnect ────────────── */

void podcast_controller_resume_downloads(struct PodcastApp *app) { dl_resume_pending(app); }

void podcast_controller_pause_all_downloads(struct PodcastApp *app) {
    if (s_storage_suspended) s_downloads_were_paused = true;
    PodcastCtrlCtx *ctx = ctl_ctx(app);
    if (!ctx) return;
    ctx->dl.user_paused = true;
    ESP_LOGI(TAG, "dl: user paused downloads");
}

void podcast_controller_resume_all_downloads(struct PodcastApp *app) {
    if (s_storage_suspended) { s_downloads_were_paused = false; return; }
    PodcastCtrlCtx *ctx = ctl_ctx(app);
    if (!ctx) return;
    task_store_retry_failed(app);
    ctx->dl.user_paused = false;
    if (ctx->dl.sem) xSemaphoreGive(ctx->dl.sem);
    ESP_LOGI(TAG, "dl: user resumed downloads");
}

bool podcast_controller_is_download_paused(struct PodcastApp *app) {
    PodcastCtrlCtx *ctx = ctl_ctx(app);
    return ctx ? ctx->dl.user_paused : false;
}

static void dl_resume_pending(PodcastApp *app)
{
    if (s_storage_suspended) return;
    if (!app || !app->model) return;
    PodcastCtrlCtx *ctx = ctl_ctx(app);
    if (!ctx) return;

    /* Ensure the worker is running */
    if (!ctx->dl.running) dl_worker_start(app);

    /* Boot already recovered interrupted jobs. Failed history is retried only
     * by an explicit user action, with bounded active admission. */
    xSemaphoreGive(ctx->dl.sem);
}

static void dl_worker_start(PodcastApp *app)
{
    PodcastCtrlCtx *ctx = ctl_ctx(app);
    if (!ctx) return;
    if (ctx->dl.running) return;
    ctx->dl.running = true;
    ctx->dl.sem = xSemaphoreCreateCounting(64, 0);
    if (!ctx->dl.sem) { ctx->dl.running = false; ESP_LOGE(TAG, "download semaphore OOM"); return; }
    if (xTaskCreatePinnedToCore(dl_worker_task, "podcast_dl", 10240, app,
                            1, &ctx->dl.task_handle, 1) != pdPASS) {
        vSemaphoreDelete(ctx->dl.sem); ctx->dl.sem = NULL; ctx->dl.running = false;
        ESP_LOGE(TAG, "download worker create failed");
    }
}

/* ── ETA telemetry getters (read by the download-task page on the LVGL thread) ── */
int podcast_dl_avg_speed_bps(void) {
    PodcastCtrlCtx *ctx = ctl_ctx(&g_podcast_app);
    return ctx ? ctx->dl.avg_bps : 0;
}
int podcast_dl_current_task_id(void) {
    PodcastCtrlCtx *ctx = ctl_ctx(&g_podcast_app);
    return ctx ? ctx->dl.current_task_id : -1;
}
int podcast_dl_current_remaining_bytes(void) {
    PodcastCtrlCtx *ctx = ctl_ctx(&g_podcast_app);
    return ctx ? ctx->dl.cur_remaining : 0;
}
int podcast_dl_bytes_per_audio_sec(void) {
    PodcastCtrlCtx *ctx = ctl_ctx(&g_podcast_app);
    return ctx ? ctx->dl.bytes_per_audio_sec : 0;
}

void controller_process_download(void)
{
    if (s_storage_reload_pending && !g_podcast_app.stopping) {
        int64_t retry_now=esp_timer_get_time();
        if(retry_now<s_storage_reload_retry_us)return;
        s_storage_reload_retry_us=retry_now+1000000;
        PodcastApp *app=&g_podcast_app;
        PodcastCtrlCtx *ctx=ctl_ctx(app);
        if (!ctx || !app->model) {
            s_storage_reload_pending=false;s_storage_suspended=false;
        } else if (!ctx->dl.running || ctx->dl.parked) {
            if (task_store_load(app)<0 || !library_init(app)) return;
            podcast_key_t *keys=NULL;int count=0,index=0;
            if (!podcast_store_queue_load(&keys,&count,&index)) return;
            free(app->model->queue);app->model->queue=keys;
            app->model->queue_count=count;app->model->queue_index=index;app->model->queue_persistent=true;
            app->model->current_episode_id=count?keys[index]:PODCAST_KEY_NONE;
            app->model->player_playing=false;
            s_storage_reload_pending=false;s_storage_suspended=false;
            ctx->dl.user_paused=s_downloads_were_paused;
            if (ctx->dl.sem&&!s_downloads_were_paused) xSemaphoreGive(ctx->dl.sem);
            app_event_fire(APP_EVENT_DOWNLOAD_CHANGED,NULL);
        }
    }
    if (s_storage_suspended || g_podcast_app.stopping) return;
    PodcastApp *app = &g_podcast_app;
    PodcastCtrlCtx *ctx = ctl_ctx(app);
    if (!app->model || !ctx) return;
    lv_status_bar_t *sb = lv_status_bar_get();
    if (sb) {
        lv_status_bar_set_download_speed(sb, ctx->dl.active ? ctx->dl.speed_bps : -1);
        lv_status_bar_set_download_active(sb, ctx->dl.active);
    }
    int64_t now = esp_timer_get_time();
    if (now < ctx->dl.next_index_retry_us) return;
    ctx->dl.next_index_retry_us = now + 1000000;
    bool terminal = false;
    podcast_model_download_lock(app);
    for (int i = 0; i < app->model->download_task_count; ++i)
        if (app->model->download_tasks[i].status >= DOWNLOAD_STATUS_COMPLETED && !app->model->download_tasks[i].persist_dirty) terminal = true;
    podcast_model_download_unlock(app);
    if (terminal) {
        library_init(app);
        task_store_prune(app);
        app_event_fire(APP_EVENT_DOWNLOAD_COMPLETED, NULL);
    }
    if (!ctx->dl.active && !audio_player_is_active()) podcast_store_cleanup(2);
    playback_save();
    if (__atomic_exchange_n(&ctx->dl.status_dirty, false, __ATOMIC_ACQ_REL)) app_event_fire(APP_EVENT_DOWNLOAD_CHANGED, NULL);
}

/* ── Cancel / delete download tasks ─────────────────────────────────────── */

/* Cancel pending/downloading tasks: abort the in-flight transfer (the worker
 * unlinks its own partial file), drop still-queued items, remove any leftover
 * partial file, and delete the persisted + in-memory record. Completed/failed
 * ids are ignored here. */
void podcast_controller_cancel_download_tasks(struct PodcastApp *app, const int *ids, int n)
{
    if (!app || !app->model || n <= 0) return;
    PodcastModel *m = app->model;
    PodcastCtrlCtx *ctx = ctl_ctx(app);
    if (!ctx) return;

    for (int k = 0; k < n; k++) {
        int tid = ids[k];
        char path[512] = {0};
        podcast_model_download_lock(app);
        int idx = dl_find_index(m, tid);
        bool cancellable = idx >= 0 && m->download_tasks[idx].status <= DOWNLOAD_STATUS_DOWNLOADING;
        if (cancellable) snprintf(path, sizeof(path), "%s", m->download_tasks[idx].file_path);
        podcast_model_download_unlock(app);
        if (!cancellable) continue;
        /* Publish deletion before cancelling/removing bytes. Failed persistence
         * leaves the live task intact and retryable. */
        if (!task_store_delete(app, tid)) {
            ESP_LOGE(TAG, "cancel: cannot persist deletion of task %d", tid);
            continue;
        }
        if (ctx->dl.current_task_id == tid && ctx->dl.active) ctx->dl.abort_current = true;
        else if (path[0]) {
            remove(path);
            char scratch[512]; dl_scratch_path(path, scratch, sizeof(scratch)); remove(scratch);
        }
    }
}

/* Remove completed/failed task records: delete the persisted JSON + in-memory
 * record but KEEP the downloaded audio file on disk. */
void podcast_controller_delete_download_records(struct PodcastApp *app, const int *ids, int n)
{
    if (!app || !app->model || n <= 0) return;
    for (int k = 0; k < n; k++)
        if (!task_store_delete(app, ids[k]))
            ESP_LOGE(TAG, "delete: checkpoint failed for task %d", ids[k]);
}

/* ── Play ─────────────────────────────────────────────────────────────── */

static void podcast_proxy_url(char *out, int out_sz, const char *url,
                               const char *endpoint);

void podcast_media_url(char *out, int out_sz, const char *url)
{
    if (!out || out_sz < 1) return;
    out[0] = '\0';
    if (!url || !url[0]) return;

    bool remote  = (strncmp(url, "http://", 7) == 0 ||
                    strncmp(url, "https://", 8) == 0);
    bool proxied = (strncmp(url, PODCAST_SERVER, strlen(PODCAST_SERVER)) == 0);

    /* Local file (/sdcard/...) or already-proxied URL → use verbatim */
    if (!remote || proxied) {
        snprintf(out, out_sz, "%s", url);
        return;
    }

    /* M4A now uses the native HTTPS Range/extractor source in audio_player. */
    snprintf(out, out_sz, "%s", url);
}

void podcast_download_url(char *out, int out_sz, const char *url)
{
    if (!out || out_sz < 1) { out[0] = '\0'; return; }
    out[0] = '\0';
    if (!url || !url[0]) return;

    bool remote  = (strncmp(url, "http://", 7) == 0 ||
                    strncmp(url, "https://", 8) == 0);
    bool proxied = (strncmp(url, PODCAST_SERVER, strlen(PODCAST_SERVER)) == 0);

    if (!remote || proxied) {
        snprintf(out, out_sz, "%s", url);
        return;
    }

    /* Use the server's byte-forwarding proxy for SD downloads.  It follows
     * the publisher's HTTPS redirects and preserves Range requests, while
     * the ESP32 only maintains a plain LAN connection.  No transcoding or
     * server-side audio buffering is involved. */
    podcast_proxy_url(out, out_sz, url, "/api/raw");
}

static void podcast_proxy_url(char *out, int out_sz, const char *url,
                               const char *endpoint)
{
    /* Build: PODCAST_SERVER/endpoint?url=<encoded> */
    char *w = out;
    const char *prefix = PODCAST_SERVER;
    while (*prefix && (w - out) < out_sz - 1) *w++ = *prefix++;
    while (*endpoint && (w - out) < out_sz - 1) *w++ = *endpoint++;
    const char *qs = "?url=";
    while (*qs && (w - out) < out_sz - 1) *w++ = *qs++;

    for (const char *p = url; *p && (w - out) < out_sz - 4; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '%' || c == '#' || c == '?' || c == '&' || c == ' ' || c == '+') {
            w += snprintf(w, 4, "%%%02X", c);
        } else {
            *w++ = c;
        }
    }
    *w = '\0';
}

/* Build the on-SD path a downloaded episode is stored at. Shared by the
 * downloader (file naming) and the player (lookup) so they can never diverge. */
/* The final on-SD file is a seekable .aac (ADTS). The raw CDN bytes are M4A
 * (or occasionally MP3) and land in a scratch .m4a first, then are remuxed
 * into the .aac path. Derive the scratch path by swapping the extension. */
static void dl_scratch_path(const char *aac_path, char *out, int out_sz)
{
    size_t len = strlen(aac_path);
    if (len >= 4 && strcasecmp(aac_path + len - 4, ".aac") == 0) {
        snprintf(out, out_sz, "%.*s.m4a", (int)(len - 4), aac_path);
    } else {
        snprintf(out, out_sz, "%s.m4a", aac_path);   /* defensive fallback */
    }
}

/* Resolve the indexed asset version using stable channel and episode keys.
 * Titles and list positions never determine a media path. */
static bool local_file_for_episode(struct PodcastApp *app, const Episode *ep, char *out, int out_sz)
{
    (void)app;
    if (!ep || !out || out_sz < 1) return false;
    if (ep->file_path[0]) { snprintf(out, out_sz, "%s", ep->file_path); return true; }
    Episode *stored = malloc(sizeof(*stored));
    if (!stored) return false;
    bool ok = podcast_store_episode(ep->id, stored) && stored->file_path[0];
    if (ok) snprintf(out, out_sz, "%s", stored->file_path);
    free(stored);
    return ok;
}

void podcast_controller_media_for_episode(struct PodcastApp *app, podcast_key_t eid,
                                          char *out, int out_sz)
{
    if (!out || out_sz < 1) return;
    out[0] = '\0';
    const Episode *ep = podcast_model_get_episode_by_id(app, eid);
    if (!ep) return;

    /* Prefer the downloaded local file if present on SD (plays offline).
     * Resolve via the local library first so a post-download title change
     * still finds the file under its original on-SD name. */
    char local[512];
    if (local_file_for_episode(app, ep, local, sizeof(local))) {
        if (library_file_complete(local)) {
            snprintf(out, out_sz, "%s", local);
            ESP_LOGI(TAG, "media: local file %s", local);
            return;
        }
    }

    /* Fall back to the network/proxy stream. */
    podcast_media_url(out, out_sz, ep->audio_url);
}

bool podcast_controller_episode_playable(struct PodcastApp *app, podcast_key_t eid)
{
    /* Downloaded local file → plays offline regardless of format. */
    char media[2560];
    podcast_controller_media_for_episode(app, eid, media, sizeof(media));
    if (strncmp(media, "/sdcard/", 8) == 0) return true;

    /* Both direct M4A and the existing MP3/AAC/HLS path can stream. */
    const Episode *ep = podcast_model_get_episode_by_id(app, eid);
    return ep && ep->audio_url[0];
}

bool podcast_controller_is_downloaded(struct PodcastApp *app, podcast_key_t eid)
{
    /* A network episode is downloaded only when its indexed asset has a valid
     * completion marker. A partial output never shows as done. */
    const Episode *ep = podcast_model_get_episode_by_id(app, eid);
    if (!ep) return false;

    char local[512];
    if (local_file_for_episode(app, ep, local, sizeof(local)))
        return library_file_complete(local);

    return false;
}

void podcast_controller_toggle_play_pause(struct PodcastApp *app)
{
    if (!app) return;
    podcast_key_t eid = podcast_model_get_current_episode_id(app);
    /* "Nothing loaded" only when there is neither an episode nor an active
     * pipeline — the Recently Played flow plays a raw file with no episode id,
     * so the pipeline itself is the source of truth there. */
    if (!podcast_key_valid(eid) && !audio_player_is_active()) return;

    if (podcast_model_is_playing(app)) {
        hal_audio_pause(true);
        podcast_model_set_playing(app, false);
        ESP_LOGI(TAG, "toggle: pause (eid=%s)", eid.text);
    } else {
        /* Resume the paused pipeline in place — position preserved.
         * (audio_player keeps the pipeline alive across an intentional pause.) */
        hal_audio_pause(false);
        podcast_model_set_playing(app, true);
        ESP_LOGI(TAG, "toggle: resume (eid=%s)", eid.text);
    }
}

void podcast_controller_play_episode(struct PodcastApp *app, podcast_key_t eid) {
    const Episode *ep = podcast_model_get_episode_by_id(app, eid);
    if (!ep || !ep->audio_url[0]) return;

    char media[2560];
    podcast_controller_media_for_episode(app, eid, media, sizeof(media));
    if (!media[0]) return;

    /* If the queue isn't already positioned on this episode, set it up from the
     * episode's channel list so prev/next walk the list's adjacent episodes.
     * (A prior "play selected" / "play channel" already positioned the queue here,
     * so its explicit selection is left untouched.) The channel page is paginated,
     * so this walks the currently-loaded page — the list the user actually saw. */
    if (!podcast_key_equal(podcast_model_queue_current(app), eid)) {
        int n = 0;
        const Episode **eps = podcast_model_get_episodes_by_channel(app, ep->channel_id, &n);
        bool queued = false;
        if (eps && n > 0) {
            podcast_key_t *ids = malloc(sizeof(*ids) * (size_t)n);
            if (ids) {
                int idx = -1;
                for (int i = 0; i < n; i++) {
                    ids[i] = eps[i]->id;
                    if (podcast_key_equal(ids[i], eid)) idx = i;
                }
                if (idx >= 0) queued = podcast_model_set_queue_at(app, ids, n, idx);
                free(ids);
            }
            free((void *)eps);
        }
        if (!queued) {
            /* Fallback: single-item queue when the channel list is unavailable. */
            podcast_key_t ids[1] = {eid};
            if (!podcast_model_set_queue(app, ids, 1)) return;
        }
    }

    /* A local file is played as-is — never fall back to the network. If it's
     * empty/missing (e.g. a download that failed), surface a clear error instead
     * of a cryptic decoder failure. */
    if (strncmp(media, "/sdcard/", 8) == 0) {
        struct stat st;
        if (stat(media, &st) != 0 || st.st_size == 0) {
            ESP_LOGW(TAG, "play: local file empty/missing: %s", media);
            lv_toast_show(tr(STR_DOWNLOAD_EMPTY), 2500);
            podcast_model_set_playing(app, false);
            return;
        }
    }

    podcast_model_set_playing(app, true);
    if(!hal_audio_play_file(media))podcast_model_set_playing(app,false);
}

void podcast_controller_play_channel(struct PodcastApp *app, podcast_key_t cid) {
    int n; const Episode **eps = podcast_model_get_episodes_by_channel(app, cid, &n);
    if (!eps || !n) return;
    podcast_key_t *ids = malloc(sizeof(*ids) * n);
    if (!ids) { free((void *)eps); return; }
    for (int i=0;i<n;i++) ids[i]=eps[i]->id;
    bool saved=podcast_model_set_queue(app,ids,n);free(ids);free((void*)eps);
    if(!saved)return;
    podcast_model_set_playing(app, true);
    podcast_controller_play_episode(app, podcast_model_queue_current(app));
}

/* Physical prev/next keys — walk the playback queue the same way the on-screen
 * buttons do. queue_next/prev already advance current_episode_id, so the player
 * page's position poll picks up the new track and refreshes its title/artist. */
void podcast_controller_play_next(struct PodcastApp *app) {
    if (!app) return;
    podcast_key_t eid = podcast_model_queue_next(app);
    if (!podcast_key_valid(eid)) return;   /* already at queue tail */
    podcast_controller_play_episode(app, eid);
}

void podcast_controller_play_prev(struct PodcastApp *app) {
    if (!app) return;
    podcast_key_t eid = podcast_model_queue_prev(app);
    if (!podcast_key_valid(eid)) return;   /* already at queue head */
    podcast_controller_play_episode(app, eid);
}

/* ── Sleep timer (player stop popup) ─────────────────────────────────────── */

static void ctl_sleep_timer_cb(lv_timer_t *t) {
    (void)t;
    podcast_controller_poll(&g_podcast_app);
}

void podcast_controller_set_sleep_timer(struct PodcastApp *app,
                                        podcast_sleep_mode_t mode, int value) {
    PodcastCtrlCtx *ctx = ctl_ctx(app);
    if (!ctx) return;
    if (mode == PODCAST_SLEEP_OFF || value <= 0) {
        podcast_controller_cancel_sleep_timer(app);
        return;
    }
    ctx->sleep_mode = mode;
    if (mode == PODCAST_SLEEP_BY_TIME) {
        ctx->sleep_deadline_us = esp_timer_get_time() + (int64_t)value * 60 * 1000000LL;
    } else {
        ctx->sleep_tracks_left = value;
    }
    ctx->sleep_was_playing = hal_audio_is_playing();
    ESP_LOGI(TAG, "sleep timer armed: mode=%d value=%d", (int)mode, value);
    lv_toast_show(tr(STR_SLEEP_TIMER_SET), 1500);
}

void podcast_controller_cancel_sleep_timer(struct PodcastApp *app) {
    PodcastCtrlCtx *ctx = ctl_ctx(app);
    if (!ctx) return;
    ctx->sleep_mode = PODCAST_SLEEP_OFF;
    ctx->sleep_tracks_left = 0;
    ctx->sleep_deadline_us = 0;
}

/* ── Download API ─────────────────────────────────────────────────────── */

bool podcast_controller_download_episode(struct PodcastApp *app, const char *url,
    const char *title, const char *channel_title)
{ return podcast_controller_download_episode_ex2(app, url, title, channel_title, PODCAST_KEY_NONE, PODCAST_KEY_NONE, 0, 0, NULL); }

bool podcast_controller_download_episode_ex(struct PodcastApp *app, const char *url,
    const char *title, const char *channel_title, podcast_key_t ch_id, podcast_key_t ep_id)
{ return podcast_controller_download_episode_ex2(app, url, title, channel_title, ch_id, ep_id, 0, 0, NULL); }

bool podcast_controller_download_episode_ex2(struct PodcastApp *app, const char *url,
    const char *title, const char *channel_title, podcast_key_t ch_id, podcast_key_t ep_id, int dur, uint64_t col_id,
    const char *pub_date)
{
    if (s_storage_suspended) {
        lv_toast_show(tr(STR_USB_HINT), 3000);
        return false;
    }
    if (!url || !url[0] || !title) return false;
    PodcastCtrlCtx *ctx = ctl_ctx(app);
    if (!ctx) return false;

    /* Keep this submission scratch off the 8 KB LVGL owner stack. */
    struct { char proxy_url[2560]; } *scratch = malloc(sizeof(*scratch));
    if (!scratch) return false;
    if (!podcast_key_valid(ch_id) || !podcast_key_valid(ep_id)) { free(scratch); return false; }
    if (!ctx->dl.running) dl_worker_start(app);
    podcast_download_url(scratch->proxy_url, sizeof(scratch->proxy_url), url);

    int task_id = task_store_create(app, title, channel_title, dur,
                                     NULL, scratch->proxy_url,
                                     ep_id, ch_id, col_id, pub_date);
    free(scratch);
    if (task_id < 0) {
        ESP_LOGE(TAG, "dl: task_store_create failed");
        return false;
    }
    if (ctx->dl.sem) xSemaphoreGive(ctx->dl.sem);
    ESP_LOGI(TAG, "dl: task %d created '%s'", task_id, title);
    return true;
}

/* ── Login ───────────────────────────────────────────────────────────── */

bool podcast_controller_login(struct PodcastApp *app, const char *n, const char *p,
    const char *cp, bool registering, bool ag, const char **err) {
    if (!n||strlen(n)<2) {*err=tr(STR_NAME_TOO_SHORT);return false;}
    if (!p||strlen(p)<4) {*err=tr(STR_PASSWORD_TOO_SHORT);return false;}
    if (registering && (!cp || strcmp(p,cp))) {*err=tr(STR_PASSWORD_MISMATCH);return false;}
    if (!ag) {*err=tr(STR_AGREE);return false;}

    /* Determine endpoint: register if passwords differ (confirm-password mode),
     * otherwise login. */
    const char *endpoint = registering ? "/api/register" : "/api/login";

    /* Build JSON body */
    const char *dev_id = podcast_model_get_device_id(app);
    char json[256];
    snprintf(json, sizeof(json),
             "{\"name\":\"%s\",\"password\":\"%s\",\"device_id\":\"%s\"}",
             n, p, dev_id ? dev_id : "");

    /* Call server */
    char url[512];
    snprintf(url, sizeof(url), "%s%s", PODCAST_SERVER, endpoint);
    ESP_LOGI(TAG, "POST %s…", url);

    int status = 0, len = 0;
    char *resp = http_post_json_sync(url, json, &status, &len);

    if (!resp || status == 0) {
        *err = tr(STR_SERVER_UNREACHABLE);
        ESP_LOGW(TAG, "Server unreachable");
        if (resp) http_free_response_body(resp);
        return false;
    }

    if (status != 200 && status != 201) {
        /* Try to extract error message from JSON response */
        cJSON *root = cJSON_Parse(resp);
        const char *msg = tr(STR_SERVER_ERROR);
        static char err_buf[128];
        if (root) {
            cJSON *e = cJSON_GetObjectItem(root, "error");
            if (e && e->valuestring) { s_strcpy(err_buf, e->valuestring, sizeof(err_buf)); msg = err_buf; }
            cJSON_Delete(root);
        }
        *err = msg;
        ESP_LOGW(TAG, "Server returned %d: %s", status, msg);
        http_free_response_body(resp);
        return false;
    }

    /* Parse user_id from response */
    cJSON *root = cJSON_Parse(resp);
    const char *uid = NULL;
    if (root) {
        cJSON *id = cJSON_GetObjectItem(root, "user_id");
        if (id && id->valuestring) uid = id->valuestring;
    }

    if (!uid) {
        *err = tr(STR_INVALID_SERVER_RESPONSE);
        ESP_LOGW(TAG, "No user_id in response");
        if (root) cJSON_Delete(root);
        http_free_response_body(resp);
        return false;
    }

    podcast_model_set_login(app, n, p, uid);
    ESP_LOGI(TAG, "%s OK — user ID: %s",
             (cp != p) ? "Register" : "Login", uid);

    if (root) cJSON_Delete(root);
    http_free_response_body(resp);
    return true;
}

/* ── Local content ───────────────────────────────────────────────────── */

/* SD-mount check — same authoritative source as the Settings storage page:
 * FatFS drive "0:" is the mounted SD volume (/sdcard). f_getfree() succeeds
 * only when a card is actually mounted. */
int hal_sdcard_is_mounted(void) {
    FATFS *fs = NULL;
    DWORD free_clst = 0;
    return f_getfree("0:/", &free_clst, &fs) == FR_OK && fs != NULL;
}

local_content_state_t podcast_controller_check_local_content(struct PodcastApp *app) {
    bool sd = hal_sdcard_is_mounted();
    if (sd) library_init(app);
    bool has = app->model && app->model->local_has_content;
    podcast_model_set_local_state(app, sd, has);
    return sd ? (has ? LOCAL_HAS_CONTENT : LOCAL_NO_CONTENT) : LOCAL_SD_MISSING;
}

/* Mid-stream network failure: reconnect and resume from the saved position,
 * rather than stopping and forcing the user to press play again.  Bounded so a
 * persistent outage eventually gives up instead of reconnecting forever. */
static void podcast_controller_auto_reconnect(struct PodcastApp *app) {
    PodcastCtrlCtx *ctx = ctl_ctx(app);
    if (!ctx) return;

    podcast_key_t eid = podcast_model_queue_current(app);
    if (!podcast_key_valid(eid)) {
        podcast_model_set_playing(app, false);
        return;
    }

    if (ctx->auto_retry_count >= AUTO_RECONNECT_MAX_ATTEMPTS) {
        ESP_LOGW(TAG, "auto-reconnect: giving up after %d attempts", ctx->auto_retry_count);
        ctx->auto_retry_count = 0;   /* a fresh user play gets a full budget again */
        podcast_model_set_playing(app, false);
        return;
    }

    int64_t now = esp_timer_get_time();
    if (now - ctx->auto_retry_at_us < AUTO_RECONNECT_INTERVAL_US)
        return;   /* still backing off — the poll re-enters shortly */

    ctx->auto_retry_at_us = now;
    ctx->auto_retry_count++;
    ESP_LOGI(TAG, "auto-reconnect %d/%d (network dropped mid-episode)",
             ctx->auto_retry_count, AUTO_RECONNECT_MAX_ATTEMPTS);
    podcast_controller_play_episode(app, eid);
}

void podcast_controller_poll(struct PodcastApp *app) {
    if (!app) return;
    PodcastCtrlCtx *ctx = ctl_ctx(app);
    if (!ctx) return;

    /* Force finish detection.  get_position_sec() flips the pipeline's `playing`
     * flag false once the I2S sink reaches FINISHED/STOPPED/ERROR.  The player
     * page's own position timer does the same while visible, but auto-advance
     * must also fire when the user is on another page (or the screen is off). */
    hal_audio_get_position_sec();

    bool now_playing = hal_audio_is_playing();
    bool was_playing = ctx->sleep_was_playing;
    bool ended = was_playing && !now_playing;   /* true→false edge */
    ctx->sleep_was_playing = now_playing;

    /* Reset the auto-reconnect budget once playback holds long enough that the
     * network has clearly recovered.  A fresh play/resume (false→true edge)
     * restarts the window; after AUTO_RECONNECT_OK_US of continuous playback the
     * consecutive-failure counter clears. */
    if (now_playing) {
        if (!was_playing) {
            ctx->auto_retry_ok_since_us = esp_timer_get_time();
        } else if (ctx->auto_retry_count > 0 &&
                   esp_timer_get_time() - ctx->auto_retry_ok_since_us >= AUTO_RECONNECT_OK_US) {
            ctx->auto_retry_count = 0;
        }
    }

    /* BY_TIME: the clock ran out while audio was still running. */
    if (ctx->sleep_mode == PODCAST_SLEEP_BY_TIME &&
        esp_timer_get_time() >= ctx->sleep_deadline_us) {
        hal_audio_stop();
        podcast_model_set_playing(app, false);
        ctx->sleep_mode = PODCAST_SLEEP_OFF;
        lv_toast_show(tr(STR_SLEEP_TIMER_STOPPED), 2000);
        return;
    }

    /* Natural end (not a pause — the model still believed it was playing).
     * The edge guard keeps a newly-started track's brief is_playing gap from
     * being mistaken for the previous track ending. */
    if (!ended || !podcast_model_is_playing(app)) return;

    /* Discriminate a genuine end from a mid-stream failure.  A long network
     * stall exhausts the EAGAIN retry budget in http_source_read(), which then
     * returns -1 and tears the pipeline down — i2s reaches FINISHED and
     * playing flips false, indistinguishable from a real end at the i2s-state
     * level.  The position, however, stops far short of the real duration.
     * A real end advances to the next episode; a mid-stream failure reconnects
     * and resumes (with a bounded retry budget) instead of stopping. */
    {
        int dur = hal_audio_get_duration_sec();
        int pos = hal_audio_get_position_sec();
        if (dur > 0 && pos < dur - PODCAST_END_SLACK_SEC) {
            ESP_LOGW(TAG, "ended early (pos=%ds < dur=%ds) — reconnecting", pos, dur);
            podcast_controller_auto_reconnect(app);
            return;
        }
    }

    /* BY_TRACKS: bounded auto-advance — the finished episode counts down, and a
     * remaining count of 0 means "stop after this one". */
    if (ctx->sleep_mode == PODCAST_SLEEP_BY_TRACKS && ctx->sleep_tracks_left > 0) {
        ctx->sleep_tracks_left--;
        if (ctx->sleep_tracks_left > 0) {
            podcast_key_t eid = podcast_model_queue_next(app);
            if (podcast_key_valid(eid)) {
                podcast_controller_play_episode(app, eid);
                return;
            }
        }
        podcast_model_set_playing(app, false);
        ctx->sleep_mode = PODCAST_SLEEP_OFF;
        lv_toast_show(tr(STR_SLEEP_TIMER_STOPPED), 2000);
        return;
    }

    /* Auto-advance: play the next episode in the current queue (the channel's
     * sort order, or the "play selected" selection).  This is the default mode —
     * and also a BY_TIME timer whose deadline has not yet been reached. */
    {
        podcast_key_t eid = podcast_model_queue_next(app);
        if (podcast_key_valid(eid)) {
            podcast_controller_play_episode(app, eid);
            return;
        }
    }

    /* Queue tail (nothing left to advance to): stop. */
    podcast_model_set_playing(app, false);
    if (ctx->sleep_mode == PODCAST_SLEEP_BY_TIME)
        ctx->sleep_mode = PODCAST_SLEEP_OFF;
}

/* Delete a channel's local audio files on SD card + metadata.
 * Called from the Local page when user left-swipes a channel and confirms. */
void podcast_controller_delete_channel_local(struct PodcastApp *app, podcast_key_t channel_id)
{
    if (!app || !app->model) return;
    PodcastModel *m = app->model;
    for (int i = m->download_task_count - 1; i >= 0; --i) {
        podcast_model_download_lock(app);
        bool matches = podcast_key_equal(m->download_tasks[i].channel_id, channel_id);
        int id = m->download_tasks[i].id;
        podcast_model_download_unlock(app);
        if (matches) podcast_controller_cancel_download_tasks(app, &id, 1);
    }
    if (podcast_store_remove_channel(channel_id)) library_init(app);
}

/* Hide the indexed asset transactionally; reclaim its files when idle. */
void podcast_controller_delete_episode_local(struct PodcastApp *app, podcast_key_t episode_id)
{
    if (!app || !app->model) return;
    library_remove_episode(app, episode_id);
}
