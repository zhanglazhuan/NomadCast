#ifndef PODCAST_STORE_H
#define PODCAST_STORE_H
#include "media_db.h"
#include "model.h"
#define PODCAST_STORE_PAGE 20
#define PODCAST_ACTIVE_JOBS 32
/* Sort: publication ASC/DESC, download DESC/ASC, duration DESC/ASC. */
typedef struct {
    int64_t order;
    podcast_key_t key;
    bool valid;
} podcast_store_cursor_t;
typedef struct {
    int pending, completed, failed, total;
} podcast_job_counts_t;
bool podcast_store_init(void);
bool podcast_store_channels(const Channel *channels, int count);
bool podcast_store_episodes(const Episode *episodes, int count);
bool podcast_store_channel(podcast_key_t key, bool local_only, Channel *out);
bool podcast_store_episode(podcast_key_t key, Episode *out);
bool podcast_store_channels_page(int category, int offset, int limit, Channel *out, int *count, int *total);
bool podcast_store_local_page(podcast_key_t channel, int sort, const podcast_store_cursor_t *cursor,
                              bool previous, Episode *out, int *count, int *total);
bool podcast_store_job_page(int cursor, bool previous, DownloadTask *out, int *count,
                            podcast_job_counts_t *totals);
bool podcast_store_job_counts(podcast_job_counts_t *totals);
bool podcast_store_job_get(int id, DownloadTask *out);
int podcast_store_job_create(DownloadTask *task);
bool podcast_store_job_update(const DownloadTask *task);
bool podcast_store_job_delete(int id);
bool podcast_store_jobs_load(DownloadTask *out, int *count, bool recover);
bool podcast_store_jobs_retry(void);
bool podcast_store_remove_episode(podcast_key_t episode);
bool podcast_store_remove_channel(podcast_key_t channel);
bool podcast_store_update_metadata(podcast_key_t episode, int duration, const char *pub_date);
bool podcast_store_progress_get(podcast_key_t episode, int *position, bool *completed, int64_t *updated);
bool podcast_store_progress_set(podcast_key_t episode, podcast_key_t channel, int position, int duration,
                                int completed);
int podcast_store_channel_progress(podcast_key_t channel, int total);
bool podcast_store_queue_save(const podcast_key_t *keys, int count, int index);
bool podcast_store_queue_index(int index);
bool podcast_store_queue_load(podcast_key_t **keys, int *count, int *index);
int podcast_store_library_count(void);
bool podcast_store_cleanup(int budget);
#endif
