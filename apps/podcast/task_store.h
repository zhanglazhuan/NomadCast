#ifndef TASK_STORE_H
#define TASK_STORE_H
#include "model.h"
/* RAM contains at most 32 active/unacknowledged jobs. All terminal history is
 * indexed in SQLite and read through podcast_store_job_page(). */
int task_store_load(struct PodcastApp *app);
int task_store_create(struct PodcastApp *app, const char *episode_title, const char *channel_title,
                      int duration, const char *unused_path, const char *url, podcast_key_t episode,
                      podcast_key_t channel, uint64_t provider, const char *pub_date);
bool task_store_update(struct PodcastApp *app, int id);
bool task_store_delete(struct PodcastApp *app, int id);
void task_store_retry_dirty(struct PodcastApp *app);
void task_store_prune(struct PodcastApp *app);
bool task_store_retry_failed(struct PodcastApp *app);
#endif
