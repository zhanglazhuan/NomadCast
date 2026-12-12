/**
 * @file model.h
 * @brief Podcast app data model — Channel/Episode terminology (Apple Podcasts)
 */
#ifndef PODCAST_MODEL_H
#define PODCAST_MODEL_H

#include <stddef.h>
#include <time.h>

/* Global CJK font set by main.c — use instead of lv_font_montserrat_* */
struct _lv_font_t;
extern const struct _lv_font_t *g_cjk_font;

#include <stdbool.h>
#include "identity.h"
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

struct PodcastApp;

/* ── Download status ─────────────────────────────────────────────────────── */

typedef enum {
    DOWNLOAD_STATUS_PENDING = 0,
    DOWNLOAD_STATUS_DOWNLOADING,
    DOWNLOAD_STATUS_COMPLETED,
    DOWNLOAD_STATUS_FAILED,
} download_status_t;

/* ── Download task ───────────────────────────────────────────────────────── */

typedef struct {
    int     id;
    podcast_key_t episode_id;
    podcast_key_t channel_id;
    uint64_t collection_id;
    char    episode_title[256];   /* match Episode.title[256] — 128 truncated long
                                     CJK titles mid-UTF-8, forking a duplicate
                                     "identical" local episode (资讯早7点 bug) */
    char    channel_title[256];   /* match Channel.title[256] */
    download_status_t status;
    int     progress;
    int     duration_sec;
    bool    persist_dirty;      /* latest state still needs a durable checkpoint */
    bool    finalizing;          /* transient (never persisted): HTTP bytes are done,
                                    the worker is now remuxing MP4→ADTS to disk */
    time_t  created_at;          /* epoch — for 3-day filtering */
    char    pub_date[128];       /* network feed published date (iTunes releaseDate);
                                    persisted so the local list can reproduce the
                                    network episode order (see view_channel sort) */
    char    file_path[512];      /* SD-card path to saved audio */
    char    audio_url[1024];     /* original CDN URL (for retry) */
} DownloadTask;

/* ── Channel categories ──────────────────────────────────────────────────── */

typedef enum {
    CHANNEL_CATEGORY_NEWS_SOCIETY = 0,   /* News, society & culture */
    CHANNEL_CATEGORY_BUSINESS_TECH,      /* Business, tech */
    CHANNEL_CATEGORY_ARTS_HISTORY,       /* Arts, history */
    CHANNEL_CATEGORY_COMEDY_LIFE,        /* Comedy, leisure, health & fitness */
    CHANNEL_CATEGORY_CRIME_EDU,          /* True crime, education */
    CHANNEL_CATEGORY_OTHERS,             /* Other uncategorized */
    CHANNEL_CATEGORY_COUNT
} channel_category_t;

/* ── Channel (podcast show) ──────────────────────────────────────────────── */

typedef struct {
    podcast_key_t id;
    uint64_t collection_id;    /* Apple collectionId */
    char    title[256];
    char    artist[128];
    char    feed_url[2048];   /* RSS feed URL */
    char    artwork_url[2048];
    char    genre[64];
    int     episode_count;    /* total episodes in this channel */
    bool    downloaded;
    char    description[512];
    char    upload_time[64];
    int     play_count;
    channel_category_t category;
    uint32_t card_color;
} Channel;

/* ── Episode (single podcast episode) ───────────────────────────────────── */

typedef struct {
    podcast_key_t id;
    int64_t storage_order; /* opaque SQL keyset ordering value */
    int asset_task_id; /* content generation used by durable deletion barriers */
    podcast_key_t url_alias; /* exact enclosure URL alias for GUID backfill */
    char file_path[512]; /* existing audio never needs renaming during migration */
    podcast_key_t channel_id;
    uint64_t collection_id;
    long long track_id;       /* Apple trackId */
    char    title[256];
    char    audio_url[2048];
    char    audio_type[64];
    long long audio_length;
    int     duration_sec;
    char    description[512];
    char    pub_date[128];
    time_t  downloaded_at;   /* local downloads only: epoch when the file finished */
} Episode;

/* ── Search results ──────────────────────────────────────────────────────── */

typedef struct {
    Channel *channels;
    int      channel_count;
    Episode *episodes;
    int      episode_count;
    char     query[64];
} SearchResults;

/* ── Network content state ───────────────────────────────────────────────── */

typedef enum {
    NET_STATE_IDLE,
    NET_STATE_LOADING,
    NET_STATE_READY,
    NET_STATE_ERROR,
    NET_STATE_OFFLINE,
} net_state_t;

/* ── Model ───────────────────────────────────────────────────────────────── */

typedef struct PodcastModel {
    Channel  *network_channels;
    int       network_channel_count;
    int       network_channels_shown[CHANNEL_CATEGORY_COUNT];
    int       network_active_category;  /* last selected category tab */

    /* In-session list state: scroll position + last dropdown selection
     * (0=all, 1..N=category+1). Freed with the model when the podcast app
     * exits; not persisted. */
    int       network_scroll_y;
    int       network_tab_index;
    int       local_scroll_y;
    int       local_tab_index;

    Episode  *network_episodes;
    int       network_episode_count;

    net_state_t net_state;
    char    net_error[256];

    SearchResults search_results;

    Channel current_channel_snapshot;
    Channel *current_channel;
    podcast_key_t current_channel_id; /* stable across array replacement/realloc */
    Episode *current_channel_episodes;
    int      current_channel_episode_count;
    int      current_channel_total_episodes;  /* total in RSS feed (may be > episode_count) */

    Channel *local_channels;
    int      local_channel_count;
    Episode *lookup_episode; /* one on-demand SQL row */
    Channel *lookup_channel; /* one on-demand SQL row */
    bool     local_sd_mounted;
    bool     local_has_content;

    podcast_key_t *queue;
    int     queue_count;
    int     queue_index;
    bool    player_playing;
    podcast_key_t current_episode_id;
    bool queue_persistent; /* false for online playback started without SD */

    char    search_history[10][64];
    int     search_history_count;

    DownloadTask *download_tasks;
    int           download_task_count;
    int           download_task_capacity;
    SemaphoreHandle_t task_store_mutex; /* serializes disk commits, never nested in download_mutex */
    SemaphoreHandle_t download_mutex; /* protects task array vs worker */

    int     font_size;         /* 0=Small, 1=Medium, 2=Large */
    int     download_quality;  /* 0=Low(64k), 1=Med(128k), 2=High(320k) */

    bool    logged_in;
    char    username[64];
    char    password[64];      /* persisted to NVS */
    char    user_id[64];       /* server-generated: yyyymmddhhmmss-deviceID */
    char    device_id[32];     /* unique per device, persisted to NVS */
} PodcastModel;

#define NETWORK_PAGE_SIZE      10
#define EPISODES_PER_PAGE      10

/* Presentation intent is independent of identity: one channel can be shown
 * from the remote catalog and the local library at the same time. */
typedef struct {
    podcast_key_t channel_id;
    bool local_view;
} podcast_channel_ref_t;

/* ── Lifecycle ───────────────────────────────────────────────────────────── */

void podcast_model_init(struct PodcastApp *app);
void podcast_model_deinit(struct PodcastApp *app);
void podcast_model_download_lock(struct PodcastApp *app);
void podcast_model_download_unlock(struct PodcastApp *app);

/* ── Data import ─────────────────────────────────────────────────────────── */

void podcast_model_import_channels(struct PodcastApp *app, Channel *channels, int count);
void podcast_model_append_channels(struct PodcastApp *app, Channel *channels, int count);
void podcast_model_import_episodes(struct PodcastApp *app, Episode *episodes, int count);

void podcast_model_set_search_results(struct PodcastApp *app,
                                       Channel *channels, int channel_count,
                                       Episode *episodes, int episode_count,
                                       const char *query);
void podcast_model_clear_search_results(struct PodcastApp *app);
void podcast_model_set_net_state(struct PodcastApp *app, net_state_t state, const char *error);

/* ── Channel queries ─────────────────────────────────────────────────────── */

const Channel *podcast_model_get_channel_by_id(struct PodcastApp *app, podcast_key_t channel_id);
const Channel *podcast_model_get_channel_for_view(struct PodcastApp *app, podcast_key_t channel_id, bool local_view);
int podcast_model_get_channel_count_by_category(struct PodcastApp *app, channel_category_t cat);
const Channel **podcast_model_get_channels_by_category(struct PodcastApp *app, channel_category_t cat, int *out_count);

/* ── Episode queries ─────────────────────────────────────────────────────── */

const Episode *podcast_model_get_episode_by_id(struct PodcastApp *app, podcast_key_t episode_id);
const Episode **podcast_model_get_episodes_by_channel(struct PodcastApp *app, podcast_key_t channel_id, int *out_count);

/** Adopt a decoder-reported real duration (from a completed playback) into the
 *  transient network stores that may still show a wrong feed itunes:duration.
 *  Local-episode persistence is handled separately by library_update_duration. */
void podcast_model_update_episode_duration(struct PodcastApp *app, podcast_key_t episode_id, int duration_sec);

/* ── Local content ───────────────────────────────────────────────────────── */

const Channel **podcast_model_get_downloaded_channels_by_category(struct PodcastApp *app, channel_category_t cat, int *out_count);
void podcast_model_set_local_state(struct PodcastApp *app, bool sd_mounted, bool has_content);
bool podcast_model_is_local_sd_mounted(struct PodcastApp *app);
bool podcast_model_has_local_content(struct PodcastApp *app);

/* ── Player queue ────────────────────────────────────────────────────────── */

bool podcast_model_set_queue(struct PodcastApp *app, const podcast_key_t *episode_ids, int count);
bool podcast_model_set_queue_at(struct PodcastApp *app, const podcast_key_t *ids, int count, int index);
podcast_key_t podcast_model_queue_next(struct PodcastApp *app);
podcast_key_t podcast_model_queue_prev(struct PodcastApp *app);
podcast_key_t podcast_model_queue_current(struct PodcastApp *app);
void podcast_model_set_playing(struct PodcastApp *app, bool playing);
bool podcast_model_is_playing(struct PodcastApp *app);
podcast_key_t podcast_model_get_current_episode_id(struct PodcastApp *app);

/* ── Search ──────────────────────────────────────────────────────────────── */

void podcast_model_add_search_history(struct PodcastApp *app, const char *query);
void podcast_model_clear_search_history(struct PodcastApp *app);
int  podcast_model_get_search_history_count(struct PodcastApp *app);
const char *podcast_model_get_search_history_item(struct PodcastApp *app, int index);

/* ── Download tasks ──────────────────────────────────────────────────────── */

const DownloadTask *podcast_model_get_download_tasks(struct PodcastApp *app, int *out_count);
int  podcast_model_get_pending_download_count(struct PodcastApp *app);
void podcast_model_delete_download_tasks(struct PodcastApp *app, const int *task_ids, int count);
void podcast_model_cancel_download_tasks(struct PodcastApp *app, const int *task_ids, int count);

/* ── Login ───────────────────────────────────────────────────────────────── */

void podcast_model_set_login(struct PodcastApp *app, const char *username, const char *password, const char *user_id);
void podcast_model_logout(struct PodcastApp *app);
bool podcast_model_is_logged_in(struct PodcastApp *app);
const char *podcast_model_get_username(struct PodcastApp *app);
const char *podcast_model_get_password(struct PodcastApp *app);
const char *podcast_model_get_user_id(struct PodcastApp *app);
const char *podcast_model_get_device_id(struct PodcastApp *app);

/* ── User settings ────────────────────────────────────────────────────────── */

int  podcast_model_get_font_size(struct PodcastApp *app);
void podcast_model_set_font_size(struct PodcastApp *app, int size);
int  podcast_model_get_download_quality(struct PodcastApp *app);
void podcast_model_set_download_quality(struct PodcastApp *app, int quality);


/* ── Network content ─────────────────────────────────────────────────────── */

bool podcast_model_load_more_network_channels(struct PodcastApp *app, channel_category_t cat);
int  podcast_model_get_network_shown(struct PodcastApp *app, channel_category_t cat);
int  podcast_model_get_network_active_category(struct PodcastApp *app);
void podcast_model_set_network_active_category(struct PodcastApp *app, int cat);
int  podcast_model_get_network_total(struct PodcastApp *app, channel_category_t cat);
const Channel **podcast_model_get_network_page(struct PodcastApp *app, channel_category_t cat,
                                                int offset, int limit, int *out_count);
net_state_t podcast_model_get_net_state(struct PodcastApp *app);
const char *podcast_model_get_net_error(struct PodcastApp *app);

/* ── Current channel detail ──────────────────────────────────────────────── */

void podcast_model_set_current_channel(struct PodcastApp *app, const Channel *channel,
                                        Episode *episodes, int episode_count);
const Channel *podcast_model_get_current_channel(struct PodcastApp *app);
const Episode *podcast_model_get_current_channel_episode(struct PodcastApp *app, int index);
int podcast_model_get_current_channel_episode_count(struct PodcastApp *app);

/* ── Compatibility wrappers ──────────────────────────────────────────────── */

static inline bool podcast_model_is_network_ready(struct PodcastApp *app) {
    return podcast_model_get_net_state(app) == NET_STATE_READY;
}
static inline const char *podcast_model_get_network_error(struct PodcastApp *app) {
    return podcast_model_get_net_error(app);
}
static inline void podcast_model_set_network_ready(struct PodcastApp *app) {
    podcast_model_set_net_state(app, NET_STATE_READY, NULL);
}
static inline void podcast_model_set_network_error(struct PodcastApp *app, const char *msg) {
    podcast_model_set_net_state(app, NET_STATE_ERROR, msg);
}

#endif /* PODCAST_MODEL_H */
