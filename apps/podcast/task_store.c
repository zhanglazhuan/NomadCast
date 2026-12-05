#include "task_store.h"
#include "app.h"
#include "podcast_store.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
static int find_task(PodcastModel *m, int id) {
    for (int i = 0; i < m->download_task_count; i++)
        if (m->download_tasks[i].id == id)
            return i;
    return -1;
}
static bool store_lock(PodcastModel *m) {
    return xSemaphoreTake(m->task_store_mutex, portMAX_DELAY) == pdTRUE;
}
static void store_unlock(PodcastModel *m) { xSemaphoreGive(m->task_store_mutex); }
static bool reserve(PodcastModel *m) {
    if (m->download_tasks)
        return true;
    m->download_tasks = calloc(PODCAST_ACTIVE_JOBS, sizeof(*m->download_tasks));
    if (!m->download_tasks)
        return false;
    m->download_task_capacity = PODCAST_ACTIVE_JOBS;
    return true;
}
static void prune_terminal(PodcastApp *app) {
    PodcastModel *m = app->model;
    podcast_model_download_lock(app);
    int n = 0;
    for (int i = 0; i < m->download_task_count; i++)
        if (m->download_tasks[i].status < DOWNLOAD_STATUS_COMPLETED || m->download_tasks[i].persist_dirty)
            m->download_tasks[n++] = m->download_tasks[i];
    m->download_task_count = n;
    podcast_model_download_unlock(app);
}
int task_store_load(PodcastApp *app) {
    if (!app || !app->model)
        return -1;
    PodcastModel *m = app->model;
    if (!store_lock(m))
        return -1;
    DownloadTask *loaded = calloc(PODCAST_ACTIVE_JOBS, sizeof(*loaded));
    if (!loaded) {
        store_unlock(m);
        return -1;
    }
    int count = 0;
    bool ok = podcast_store_jobs_load(loaded, &count, true);
    if (ok) {
        podcast_model_download_lock(app);
        free(m->download_tasks);
        m->download_tasks = loaded;
        m->download_task_count = count;
        m->download_task_capacity = PODCAST_ACTIVE_JOBS;
        podcast_model_download_unlock(app);
    } else
        free(loaded);
    store_unlock(m);
    return ok ? count : -1;
}
int task_store_create(PodcastApp *app, const char *ep_title, const char *ch_title, int duration,
                      const char *path, const char *url, podcast_key_t episode, podcast_key_t channel,
                      uint64_t provider, const char *pub) {
    (void)path;
    if (!app || !app->model || !url || !url[0] || strlen(url) >= sizeof(((DownloadTask *)0)->audio_url) ||
        !podcast_key_is_episode(episode) || !podcast_key_is_channel(channel) ||
        (provider && !podcast_key_equal(channel, podcast_key_apple(provider))))
        return -1;
    PodcastModel *m = app->model;
    if (!store_lock(m))
        return -1;
    prune_terminal(app);
    if (!reserve(m) || m->download_task_count >= PODCAST_ACTIVE_JOBS) {
        store_unlock(m);
        return -1;
    }
    DownloadTask *t = calloc(1, sizeof(*t));
    if (!t) {
        store_unlock(m);
        return -1;
    }
    t->episode_id = episode;
    t->channel_id = channel;
    t->collection_id = provider;
    t->duration_sec = duration;
    t->created_at = time(NULL);
    snprintf(t->episode_title, sizeof(t->episode_title), "%s", ep_title ? ep_title : "");
    snprintf(t->channel_title, sizeof(t->channel_title), "%s", ch_title ? ch_title : "");
    snprintf(t->audio_url, sizeof(t->audio_url), "%s", url);
    snprintf(t->pub_date, sizeof(t->pub_date), "%s", pub ? pub : "");
    int id = podcast_store_job_create(t);
    if (id > 0) {
        podcast_model_download_lock(app);
        m->download_tasks[m->download_task_count++] = *t;
        podcast_model_download_unlock(app);
    }
    free(t);
    store_unlock(m);
    return id;
}
bool task_store_update(PodcastApp *app, int id) {
    if (!app || !app->model)
        return false;
    PodcastModel *m = app->model;
    if (!store_lock(m))
        return false;
    DownloadTask *snapshot = malloc(sizeof(*snapshot));
    if (!snapshot) {
        store_unlock(m);
        return false;
    }
    podcast_model_download_lock(app);
    int i = find_task(m, id);
    if (i >= 0) {
        m->download_tasks[i].persist_dirty = true;
        *snapshot = m->download_tasks[i];
    }
    podcast_model_download_unlock(app);
    bool ok = i >= 0 && podcast_store_job_update(snapshot);
    if (ok) {
        podcast_model_download_lock(app);
        i = find_task(m, id);
        if (i >= 0 && m->download_tasks[i].status == snapshot->status &&
            m->download_tasks[i].progress == snapshot->progress &&
            m->download_tasks[i].duration_sec == snapshot->duration_sec)
            m->download_tasks[i].persist_dirty = false;
        podcast_model_download_unlock(app);
    }
    free(snapshot);
    store_unlock(m);
    return ok;
}
bool task_store_delete(PodcastApp *app, int id) {
    if (!app || !app->model)
        return false;
    PodcastModel *m = app->model;
    if (!store_lock(m))
        return false;
    bool ok = podcast_store_job_delete(id);
    if (ok) {
        podcast_model_download_lock(app);
        int i = find_task(m, id);
        if (i >= 0) {
            memmove(&m->download_tasks[i], &m->download_tasks[i + 1],
                    (size_t)(m->download_task_count - i - 1) * sizeof(*m->download_tasks));
            m->download_task_count--;
        }
        podcast_model_download_unlock(app);
    }
    store_unlock(m);
    return ok;
}
void task_store_retry_dirty(PodcastApp *app) {
    if (!app || !app->model)
        return;
    int ids[4], n = 0;
    PodcastModel *m = app->model;
    podcast_model_download_lock(app);
    for (int i = 0; i < m->download_task_count && n < 4; i++)
        if (m->download_tasks[i].persist_dirty)
            ids[n++] = m->download_tasks[i].id;
    podcast_model_download_unlock(app);
    for (int i = 0; i < n; i++)
        task_store_update(app, ids[i]);
}
void task_store_prune(PodcastApp *app) {
    if (app && app->model && store_lock(app->model)) {
        prune_terminal(app);
        store_unlock(app->model);
    }
}
bool task_store_retry_failed(PodcastApp *app) {
    if (!app || !app->model || !podcast_store_jobs_retry())
        return false;
    /* Merge new pending jobs; never replace a live worker's in-flight state. */
    DownloadTask *pending = calloc(PODCAST_ACTIVE_JOBS, sizeof(*pending));
    if (!pending)
        return false;
    int count = 0;
    bool ok = podcast_store_jobs_load(pending, &count, false);
    PodcastModel *m = app->model;
    if (ok && store_lock(m)) {
        prune_terminal(app);
        if (!reserve(m))
            ok = false;
        podcast_model_download_lock(app);
        for (int i = 0; ok && i < count; i++)
            if (find_task(m, pending[i].id) < 0) {
                if (m->download_task_count >= PODCAST_ACTIVE_JOBS) {
                    ok = false;
                    break;
                }
                m->download_tasks[m->download_task_count++] = pending[i];
            }
        podcast_model_download_unlock(app);
        store_unlock(m);
    }
    free(pending);
    return ok;
}
