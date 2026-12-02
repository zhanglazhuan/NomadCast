#ifndef PODCAST_VIEW_LOCAL_H
#define PODCAST_VIEW_LOCAL_H

#include <lvgl.h>

struct PodcastApp;

void podcast_view_local_init_registry(struct PodcastApp* app);

/* Unregister the once-registered download-complete listener on app stop.
 * Called from podcast_view_deinit. */
void podcast_view_local_deinit(void);

#endif // PODCAST_VIEW_LOCAL_H
