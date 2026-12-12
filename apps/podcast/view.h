#ifndef PODCAST_VIEW_H
#define PODCAST_VIEW_H

#include <lvgl.h>
#include "page_navigator.h"
#include "model.h"
#include "app.h"

#ifdef __cplusplus
extern "C" {
#endif

struct PodcastApp;

#define PODCAST_PAGE_ID_MAX 12

enum podcast_page_id_t {
    PAGE_NONE = 0,
    PAGE_NETWORK,        // 1 — Network page
    PAGE_LOCAL,          // 2 — Local page
    PAGE_CHANNEL,          // 3 — Channel page
    PAGE_PLAYER,         // 4 — Player page
    PAGE_SEARCH,         // 5 — Search page
    PAGE_SEARCH_RESULTS, // 6 — Search results page
    PAGE_PROFILE,        // 7 — Profile page
    PAGE_SETTINGS,       // 8 — Settings page
    PAGE_DOWNLOAD_TASK,  // 9 — Download task page
    PAGE_LOGIN,          // 10 — Login page
    PAGE_RECENTLY_PLAYED, // 11 — Recently played page
};

typedef struct PodcastView {
    page_navigator_t page_nav;
} PodcastView;

void podcast_view_init(struct PodcastApp* app);
void podcast_view_deinit(struct PodcastApp* app);

// Subpage registration function declarations
void podcast_view_network_init_registry(struct PodcastApp* app);
void podcast_view_local_init_registry(struct PodcastApp* app);
void podcast_view_album_init_registry(struct PodcastApp* app);
void podcast_view_player_init_registry(struct PodcastApp* app);
void podcast_view_search_init_registry(struct PodcastApp* app);
void podcast_view_search_results_init_registry(struct PodcastApp* app);
void podcast_view_profile_init_registry(struct PodcastApp* app);
void podcast_view_settings_init_registry(struct PodcastApp* app);
void podcast_view_download_task_init_registry(struct PodcastApp* app);
void podcast_view_login_init_registry(struct PodcastApp* app);
void podcast_view_recently_played_init_registry(struct PodcastApp* app);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif // PODCAST_VIEW_H
