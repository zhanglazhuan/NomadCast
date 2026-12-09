/* SQLite repositories. Every callback is executed by media_db's owner; model
 * locks are never held across a database operation or filesystem sync. */
#include "podcast_store.h"
#include "mp4_remux.h"
#include "storage_paths.h"
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
static const char *nonnull_text(const char *value) { return value ? value : ""; }
#define PREP(sql)                                                                                            \
    do {                                                                                                     \
        rc = sqlite3_prepare_v2(db, sql, -1, &s, NULL);                                                      \
        if (rc != SQLITE_OK)                                                                                 \
            goto done;                                                                                       \
    } while (0)
#define TXT(i, v)                                                                                            \
    do {                                                                                                     \
        rc = sqlite3_bind_text(s, i, nonnull_text(v), -1, SQLITE_TRANSIENT);                                 \
        if (rc != SQLITE_OK)                                                                                 \
            goto done;                                                                                       \
    } while (0)
#define NUM(i, v)                                                                                            \
    do {                                                                                                     \
        rc = sqlite3_bind_int64(s, i, (sqlite3_int64)(v));                                                   \
        if (rc != SQLITE_OK)                                                                                 \
            goto done;                                                                                       \
    } while (0)
#define STEP()                                                                                               \
    do {                                                                                                     \
        rc = sqlite3_step(s);                                                                                \
        if (rc == SQLITE_DONE)                                                                               \
            rc = SQLITE_OK;                                                                                  \
        if (rc != SQLITE_OK)                                                                                 \
            goto done;                                                                                       \
    } while (0)
#define FIN()                                                                                                \
    do {                                                                                                     \
        sqlite3_finalize(s);                                                                                 \
        s = NULL;                                                                                            \
    } while (0)
static const char *col_text(sqlite3_stmt *s, int column) {
    const unsigned char *p = sqlite3_column_text(s, column);
    return p ? (const char *)p : "";
}
static void text_copy(sqlite3_stmt *s, int col, char *out, size_t size) {
    snprintf(out, size, "%s", col_text(s, col));
}
static uint64_t provider_id(sqlite3_stmt *s, int col) {
    const char *p = col_text(s, col);
    char *end;
    errno = 0;
    uint64_t v = strtoull(p, &end, 10);
    return !errno && p[0] && !*end ? v : 0;
}
static int no_operation(sqlite3 *db, void *arg) {
    (void)db;
    (void)arg;
    return SQLITE_OK;
}
bool podcast_store_init(void) { return media_db_init() && media_db_run(no_operation, NULL) == SQLITE_OK; }
static int64_t pub_order(const char *date) {
    int y = 0, m = 0, d = 0, h = 0, n = 0, sec = 0;
    if (!date)
        return 0;
    if (sscanf(date, "%d-%d-%dT%d:%d:%d", &y, &m, &d, &h, &n, &sec) < 3) {
        char month[4] = {0};
        if (sscanf(date, "%*3s, %d %3s %d %d:%d:%d", &d, month, &y, &h, &n, &sec) < 3)
            return 0;
        const char *months = "JanFebMarAprMayJunJulAugSepOctNovDec";
        const char *p = strstr(months, month);
        m = p ? (int)(p - months) / 3 + 1 : 0;
    }
    if (y < 1 || m < 1 || m > 12 || d < 1 || d > 31)
        return 0;
    /* Stable sortable calendar value; the original string remains available. */
    return (((((int64_t)y * 13 + m) * 32 + d) * 24 + h) * 60 + n) * 60 + sec;
}
static int put_channel(sqlite3 *db, const Channel *c) {
    sqlite3_stmt *s = NULL;
    int rc;
    char provider[21];
    snprintf(provider, sizeof(provider), "%" PRIu64, c->collection_id);
    PREP("INSERT INTO channels(id,provider_id,title,artist,feed_url,artwork_url,genre,category) "
         "VALUES(?,?,?,?,?,?,?,?) ON CONFLICT(id) DO UPDATE SET "
         "provider_id=excluded.provider_id,title=excluded.title,artist=excluded.artist,feed_url=CASE WHEN "
         "excluded.feed_url<>'' THEN excluded.feed_url ELSE channels.feed_url "
         "END,artwork_url=excluded.artwork_url,genre=excluded.genre,category=excluded.category");
    TXT(1, c->id.text);
    TXT(2, provider);
    TXT(3, c->title);
    TXT(4, c->artist);
    TXT(5, c->feed_url);
    TXT(6, c->artwork_url);
    TXT(7, c->genre);
    NUM(8, c->category);
    STEP();
done:
    sqlite3_finalize(s);
    return rc;
}
static int put_episode(sqlite3 *db, const Episode *e) {
    sqlite3_stmt *s = NULL;
    int rc;
    PREP("INSERT INTO episodes(id,channel_id,title,audio_url,pub_date,duration) VALUES(?,?,?,?,?,?) ON "
         "CONFLICT(id) DO UPDATE SET title=excluded.title,audio_url=excluded.audio_url,pub_date=CASE WHEN "
         "excluded.pub_date<>'' THEN excluded.pub_date ELSE episodes.pub_date END,duration=CASE WHEN "
         "excluded.duration>0 THEN excluded.duration ELSE episodes.duration END");
    TXT(1, e->id.text);
    TXT(2, e->channel_id.text);
    TXT(3, e->title);
    TXT(4, e->audio_url);
    TXT(5, e->pub_date);
    NUM(6, e->duration_sec);
    STEP();
done:
    sqlite3_finalize(s);
    return rc;
}
typedef struct {
    const Channel *channels;
    const Episode *episodes;
    int count;
} import_arg_t;
static int import_rows(sqlite3 *db, void *arg) {
    import_arg_t *a = arg;
    int rc = media_db_begin(db);
    if (rc != SQLITE_OK)
        return rc;
    for (int i = 0; rc == SQLITE_OK && i < a->count; i++)
        rc = a->channels ? put_channel(db, &a->channels[i]) : put_episode(db, &a->episodes[i]);
    return media_db_end(db, rc);
}
bool podcast_store_channels(const Channel *channels, int count) {
    if (count < 0 || (count && !channels))
        return false;
    import_arg_t a = {.channels = channels, .count = count};
    return media_db_run(import_rows, &a) == SQLITE_OK;
}
bool podcast_store_episodes(const Episode *episodes, int count) {
    if (count < 0 || (count && !episodes))
        return false;
    import_arg_t a = {.episodes = episodes, .count = count};
    return media_db_run(import_rows, &a) == SQLITE_OK;
}
static void read_channel(sqlite3_stmt *s, Channel *c) {
    memset(c, 0, sizeof(*c));
    c->id = podcast_key_parse(col_text(s, 0));
    c->collection_id = provider_id(s, 1);
    text_copy(s, 2, c->title, sizeof(c->title));
    text_copy(s, 3, c->artist, sizeof(c->artist));
    text_copy(s, 4, c->feed_url, sizeof(c->feed_url));
    text_copy(s, 5, c->artwork_url, sizeof(c->artwork_url));
    text_copy(s, 6, c->genre, sizeof(c->genre));
    c->category = sqlite3_column_int(s, 7);
    c->episode_count = sqlite3_column_int(s, 8);
    c->downloaded = c->episode_count > 0;
    c->card_color = 0x4caf50;
}
#define CHANNEL_FIELDS                                                                                       \
    "c.id,c.provider_id,c.title,c.artist,c.feed_url,c.artwork_url,c.genre,c.category,c.local_count"
typedef struct {
    podcast_key_t key;
    bool local;
    Channel *channel;
    Episode *episode;
    bool found;
} get_arg_t;
static int get_channel(sqlite3 *db, void *arg) {
    get_arg_t *a = arg;
    sqlite3_stmt *s = NULL;
    int rc;
    PREP("SELECT " CHANNEL_FIELDS " FROM channels c WHERE c.id=?");
    TXT(1, a->key.text);
    rc = sqlite3_step(s);
    if (rc == SQLITE_ROW) {
        read_channel(s, a->channel);
        a->found = !a->local || a->channel->episode_count > 0;
        rc = SQLITE_OK;
    } else if (rc == SQLITE_DONE)
        rc = SQLITE_OK;
done:
    sqlite3_finalize(s);
    return rc;
}
bool podcast_store_channel(podcast_key_t key, bool local, Channel *out) {
    get_arg_t a = {.key = key, .local = local, .channel = out};
    return out && media_db_run(get_channel, &a) == SQLITE_OK && a.found;
}
static void read_episode(sqlite3_stmt *s, Episode *e) {
    memset(e, 0, sizeof(*e));
    e->id = podcast_key_parse(col_text(s, 0));
    e->channel_id = podcast_key_parse(col_text(s, 1));
    text_copy(s, 2, e->title, sizeof(e->title));
    text_copy(s, 3, e->audio_url, sizeof(e->audio_url));
    text_copy(s, 4, e->pub_date, sizeof(e->pub_date));
    e->duration_sec = sqlite3_column_int(s, 5);
    text_copy(s, 6, e->file_path, sizeof(e->file_path));
    e->asset_task_id = sqlite3_column_int(s, 7);
    e->downloaded_at = (time_t)sqlite3_column_int64(s, 8);
    e->collection_id = provider_id(s, 9);
}
#define EPISODE_FIELDS                                                                                       \
    "e.id,e.channel_id,e.title,e.audio_url,e.pub_date,e.duration,CASE WHEN a.available=1 AND "               \
    "a.epoch=c.epoch THEN a.path ELSE '' "                                                                   \
    "END,coalesce(a.version,0),coalesce(a.downloaded_seq,0),c.provider_id"
static int get_episode(sqlite3 *db, void *arg) {
    get_arg_t *a = arg;
    sqlite3_stmt *s = NULL;
    int rc;
    PREP("SELECT " EPISODE_FIELDS " FROM episodes e JOIN channels c ON c.id=e.channel_id LEFT JOIN assets a "
         "ON a.episode_id=e.id WHERE e.id=?");
    TXT(1, a->key.text);
    rc = sqlite3_step(s);
    if (rc == SQLITE_ROW) {
        read_episode(s, a->episode);
        a->found = true;
        rc = SQLITE_OK;
    } else if (rc == SQLITE_DONE)
        rc = SQLITE_OK;
done:
    sqlite3_finalize(s);
    return rc;
}
bool podcast_store_episode(podcast_key_t key, Episode *out) {
    get_arg_t a = {.key = key, .episode = out};
    return out && media_db_run(get_episode, &a) == SQLITE_OK && a.found;
}
typedef struct {
    int category, offset, limit, count, total, sort;
    bool previous;
    podcast_key_t channel;
    podcast_store_cursor_t cursor;
    Channel *channels;
    Episode *episodes;
} page_arg_t;
static int channel_page(sqlite3 *db, void *arg) {
    page_arg_t *a = arg;
    sqlite3_stmt *s = NULL;
    int rc;
    PREP("SELECT count(*) FROM channels c WHERE (?<0 OR c.category=?) AND c.local_count>0");
    NUM(1, a->category);
    NUM(2, a->category);
    rc = sqlite3_step(s);
    if (rc != SQLITE_ROW)
        goto done;
    a->total = sqlite3_column_int(s, 0);
    FIN();
    PREP("SELECT " CHANNEL_FIELDS
         " FROM channels c WHERE (?<0 OR c.category=?) AND c.local_count>0 ORDER BY c.id LIMIT ? OFFSET ?");
    NUM(1, a->category);
    NUM(2, a->category);
    NUM(3, a->limit);
    NUM(4, a->offset);
    while ((rc = sqlite3_step(s)) == SQLITE_ROW && a->count < a->limit)
        read_channel(s, &a->channels[a->count++]);
    if (rc == SQLITE_DONE)
        rc = SQLITE_OK;
done:
    sqlite3_finalize(s);
    return rc;
}
bool podcast_store_channels_page(int category, int offset, int limit, Channel *out, int *count, int *total) {
    if (!out || !count || !total || limit < 1 || limit > PODCAST_STORE_PAGE || offset < 0)
        return false;
    page_arg_t a = {.category = category, .offset = offset, .limit = limit, .channels = out};
    int rc = media_db_run(channel_page, &a);
    *count = a.count;
    *total = a.total;
    return rc == SQLITE_OK;
}
static int local_page(sqlite3 *db, void *arg) {
    page_arg_t *a = arg;
    sqlite3_stmt *s = NULL;
    int rc;
    char sql[1600];
    PREP("SELECT coalesce((SELECT local_count FROM channels WHERE id=?),0)");
    TXT(1, a->channel.text);
    rc = sqlite3_step(s);
    if (rc != SQLITE_ROW)
        goto done;
    a->total = sqlite3_column_int(s, 0);
    FIN();
    const char *order = a->sort < 2 ? "a.pub_sort" : a->sort < 4 ? "a.downloaded_seq" : "a.duration";
    bool descending = a->sort == 1 || a->sort == 2 || a->sort == 4;
    bool backwards = a->previous;
    bool query_desc = descending != backwards;
    snprintf(
        sql, sizeof(sql),
        "SELECT " EPISODE_FIELDS
        ",%s FROM assets a JOIN episodes e ON e.id=a.episode_id JOIN channels c ON c.id=a.channel_id WHERE "
        "a.channel_id=? AND a.available=1 AND a.epoch=c.epoch %s ORDER BY %s %s,a.episode_id %s LIMIT 20",
        order,
        a->cursor.valid ? (query_desc ? "AND (%s,a.episode_id)<(?,?)" : "AND (%s,a.episode_id)>(?,?)") : "",
        order, query_desc ? "DESC" : "ASC", query_desc ? "DESC" : "ASC");
    if (a->cursor.valid) {
        char expanded[1600];
        const char *marker = strstr(sql, "%s");
        if (!marker) {
            rc = SQLITE_MISUSE;
            goto done;
        }
        snprintf(expanded, sizeof(expanded), "%.*s%s%s", (int)(marker - sql), sql, order, marker + 2);
        memcpy(sql, expanded, strlen(expanded) + 1);
    }
    PREP(sql);
    TXT(1, a->channel.text);
    if (a->cursor.valid) {
        NUM(2, a->cursor.order);
        TXT(3, a->cursor.key.text);
    }
    while ((rc = sqlite3_step(s)) == SQLITE_ROW && a->count < 20) {
        read_episode(s, &a->episodes[a->count]);
        a->episodes[a->count++].storage_order = sqlite3_column_int64(s, 10);
    }
    if (rc == SQLITE_DONE)
        rc = SQLITE_OK;
    if (rc == SQLITE_OK && backwards)
        for (int i = 0; i < a->count / 2; i++) {
            Episode *temporary = malloc(sizeof(*temporary));
            if (!temporary) {
                rc = SQLITE_NOMEM;
                break;
            }
            *temporary = a->episodes[i];
            a->episodes[i] = a->episodes[a->count - 1 - i];
            a->episodes[a->count - 1 - i] = *temporary;
            free(temporary);
        }
done:
    sqlite3_finalize(s);
    return rc;
}
bool podcast_store_local_page(podcast_key_t channel, int sort, const podcast_store_cursor_t *cursor,
                              bool previous, Episode *out, int *count, int *total) {
    if (!out || !count || !total || sort < 0 || sort > 5)
        return false;
    page_arg_t a = {.channel = channel, .sort = sort, .previous = previous, .episodes = out};
    if (cursor)
        a.cursor = *cursor;
    int rc = media_db_run(local_page, &a);
    *count = a.count;
    *total = a.total;
    return rc == SQLITE_OK;
}

#define JOB_FIELDS                                                                                           \
    "j.id,j.episode_id,j.channel_id,c.provider_id,e.title,c.title,j.status,j.progress,j.duration,j.created," \
    "j.path,j.audio_url,e.pub_date"
static void read_job(sqlite3_stmt *s, DownloadTask *t) {
    memset(t, 0, sizeof(*t));
    t->id = sqlite3_column_int(s, 0);
    t->episode_id = podcast_key_parse(col_text(s, 1));
    t->channel_id = podcast_key_parse(col_text(s, 2));
    t->collection_id = provider_id(s, 3);
    text_copy(s, 4, t->episode_title, sizeof(t->episode_title));
    text_copy(s, 5, t->channel_title, sizeof(t->channel_title));
    t->status = sqlite3_column_int(s, 6);
    t->progress = sqlite3_column_int(s, 7);
    t->duration_sec = sqlite3_column_int(s, 8);
    t->created_at = (time_t)sqlite3_column_int64(s, 9);
    text_copy(s, 10, t->file_path, sizeof(t->file_path));
    text_copy(s, 11, t->audio_url, sizeof(t->audio_url));
    text_copy(s, 12, t->pub_date, sizeof(t->pub_date));
}
typedef struct {
    int id, cursor, count;
    bool previous, recover;
    DownloadTask *jobs, *task;
    podcast_job_counts_t totals;
} job_arg_t;
static int job_counts(sqlite3 *db, void *arg) {
    job_arg_t *a = arg;
    sqlite3_stmt *s = NULL;
    int rc;
    PREP("SELECT status,n FROM job_counts");
    while ((rc = sqlite3_step(s)) == SQLITE_ROW) {
        int n = sqlite3_column_int(s, 1), status = sqlite3_column_int(s, 0);
        a->totals.total += n;
        if (status < 2)
            a->totals.pending += n;
        else if (status == 2)
            a->totals.completed = n;
        else
            a->totals.failed = n;
    }
    if (rc == SQLITE_DONE)
        rc = SQLITE_OK;
done:
    sqlite3_finalize(s);
    return rc;
}
bool podcast_store_job_counts(podcast_job_counts_t *totals) {
    job_arg_t a = {0};
    if (!totals)
        return false;
    int rc = media_db_run(job_counts, &a);
    *totals = a.totals;
    return rc == SQLITE_OK;
}
static int job_page(sqlite3 *db, void *arg) {
    job_arg_t *a = arg;
    sqlite3_stmt *s = NULL;
    int rc = job_counts(db, arg);
    if (rc != SQLITE_OK)
        return rc;
    char sql[768];
    snprintf(sql, sizeof(sql),
             "SELECT " JOB_FIELDS " FROM jobs j JOIN episodes e ON e.id=j.episode_id JOIN channels c ON "
             "c.id=j.channel_id %s ORDER BY j.id %s LIMIT 20",
             a->cursor ? (a->previous ? "WHERE j.id>?" : "WHERE j.id<?") : "", a->previous ? "ASC" : "DESC");
    PREP(sql);
    if (a->cursor)
        NUM(1, a->cursor);
    while ((rc = sqlite3_step(s)) == SQLITE_ROW && a->count < 20)
        read_job(s, &a->jobs[a->count++]);
    if (rc == SQLITE_DONE)
        rc = SQLITE_OK;
    if (rc == SQLITE_OK && a->previous) {
        DownloadTask *tmp = malloc(sizeof(*tmp));
        if (!tmp) {
            rc = SQLITE_NOMEM;
            goto done;
        }
        for (int i = 0; i < a->count / 2; i++) {
            *tmp = a->jobs[i];
            a->jobs[i] = a->jobs[a->count - 1 - i];
            a->jobs[a->count - 1 - i] = *tmp;
        }
        free(tmp);
    }
done:
    sqlite3_finalize(s);
    return rc;
}
bool podcast_store_job_page(int cursor, bool previous, DownloadTask *out, int *count,
                            podcast_job_counts_t *totals) {
    if (!out || !count || !totals)
        return false;
    job_arg_t a = {.cursor = cursor, .previous = previous, .jobs = out};
    int rc = media_db_run(job_page, &a);
    *count = a.count;
    *totals = a.totals;
    return rc == SQLITE_OK;
}
static int job_get(sqlite3 *db, void *arg) {
    job_arg_t *a = arg;
    sqlite3_stmt *s = NULL;
    int rc;
    PREP("SELECT " JOB_FIELDS " FROM jobs j JOIN episodes e ON e.id=j.episode_id JOIN channels c ON "
         "c.id=j.channel_id WHERE j.id=?");
    NUM(1, a->id);
    rc = sqlite3_step(s);
    if (rc == SQLITE_ROW) {
        read_job(s, a->task);
        a->count = 1;
        rc = SQLITE_OK;
    } else if (rc == SQLITE_DONE)
        rc = SQLITE_OK;
done:
    sqlite3_finalize(s);
    return rc;
}
bool podcast_store_job_get(int id, DownloadTask *out) {
    job_arg_t a = {.id = id, .task = out};
    return out && media_db_run(job_get, &a) == SQLITE_OK && a.count == 1;
}
static int job_create(sqlite3 *db, void *arg) {
    DownloadTask *t = arg;
    sqlite3_stmt *s = NULL;
    int rc = media_db_begin(db);
    if (rc != SQLITE_OK)
        return rc;
    PREP("SELECT sum(n) FROM job_counts WHERE status<2");
    rc = sqlite3_step(s);
    if (rc != SQLITE_ROW)
        goto done;
    if (sqlite3_column_int(s, 0) >= PODCAST_ACTIVE_JOBS) {
        rc = SQLITE_FULL;
        goto done;
    }
    FIN();
    char provider[21];
    snprintf(provider, sizeof(provider), "%" PRIu64, t->collection_id);
    PREP("INSERT OR IGNORE INTO channels(id,provider_id,title) VALUES(?,?,?)");
    TXT(1, t->channel_id.text);
    TXT(2, provider);
    TXT(3, t->channel_title);
    STEP();
    FIN();
    PREP("INSERT OR IGNORE INTO episodes(id,channel_id,title,audio_url,pub_date,duration) "
         "VALUES(?,?,?,?,?,?)");
    TXT(1, t->episode_id.text);
    TXT(2, t->channel_id.text);
    TXT(3, t->episode_title);
    TXT(4, t->audio_url);
    TXT(5, t->pub_date);
    NUM(6, t->duration_sec);
    STEP();
    FIN();
    PREP("INSERT INTO jobs(episode_id,channel_id,epoch,status,progress,duration,created,path,audio_url) "
         "SELECT ?,id,epoch,0,0,?,?,?,? FROM channels WHERE id=?");
    TXT(1, t->episode_id.text);
    NUM(2, t->duration_sec);
    NUM(3, t->created_at);
    TXT(4, "");
    TXT(5, t->audio_url);
    TXT(6, t->channel_id.text);
    STEP();
    FIN();
    sqlite3_int64 id = sqlite3_last_insert_rowid(db);
    if (id <= 0 || id >= INT_MAX) {
        rc = SQLITE_FULL;
        goto done;
    }
    t->id = (int)id;
    if (!podcast_storage_audio_path(t->channel_id, t->episode_id, t->id, t->file_path,
                                    sizeof(t->file_path))) {
        rc = SQLITE_TOOBIG;
        goto done;
    }
    PREP("UPDATE jobs SET path=? WHERE id=?");
    TXT(1, t->file_path);
    NUM(2, t->id);
    STEP();
done:
    sqlite3_finalize(s);
    return media_db_end(db, rc);
}
int podcast_store_job_create(DownloadTask *task) {
    return task && media_db_run(job_create, task) == SQLITE_OK ? task->id : -1;
}
static int job_update(sqlite3 *db, void *arg) {
    const DownloadTask *t = arg;
    sqlite3_stmt *s = NULL;
    int rc = media_db_begin(db);
    if (rc != SQLITE_OK)
        return rc;
    PREP("UPDATE jobs SET status=?,progress=?,duration=? WHERE id=? AND episode_id=? AND channel_id=? AND "
         "path=?");
    NUM(1, t->status);
    NUM(2, t->progress);
    NUM(3, t->duration_sec);
    NUM(4, t->id);
    TXT(5, t->episode_id.text);
    TXT(6, t->channel_id.text);
    TXT(7, t->file_path);
    STEP();
    if (sqlite3_changes(db) != 1) {
        rc = SQLITE_NOTFOUND;
        goto done;
    }
    FIN();
    if (t->status == DOWNLOAD_STATUS_COMPLETED) {
        PREP("UPDATE episodes SET duration=CASE WHEN ?>0 THEN ? ELSE duration END WHERE id=?");
        NUM(1, t->duration_sec);
        NUM(2, t->duration_sec);
        TXT(3, t->episode_id.text);
        STEP();
        FIN();
        PREP("INSERT OR IGNORE INTO cleanup(path) SELECT a.path FROM assets a JOIN jobs j ON "
             "j.episode_id=a.episode_id JOIN channels c ON c.id=j.channel_id WHERE j.id=? AND "
             "j.epoch=c.epoch AND j.id>a.version AND a.path<>j.path");
        NUM(1, t->id);
        STEP();
        FIN();
        PREP("INSERT INTO "
             "assets(episode_id,channel_id,epoch,version,path,available,downloaded_seq,pub_sort,duration) "
             "SELECT j.episode_id,j.channel_id,j.epoch,j.id,j.path,1,j.id,?,j.duration FROM jobs j JOIN "
             "channels c ON c.id=j.channel_id WHERE j.id=? AND j.epoch=c.epoch ON CONFLICT(episode_id) DO "
             "UPDATE SET "
             "epoch=excluded.epoch,version=excluded.version,path=excluded.path,available=1,downloaded_seq="
             "excluded.downloaded_seq,pub_sort=excluded.pub_sort,duration=excluded.duration WHERE "
             "excluded.version>assets.version OR (excluded.version=assets.version AND assets.available=1)");
        NUM(1, pub_order(t->pub_date));
        NUM(2, t->id);
        STEP();
        FIN();
        /* Stale completions must reclaim their own file version. */
        PREP("INSERT OR IGNORE INTO cleanup(path) SELECT j.path FROM jobs j JOIN channels c ON "
             "c.id=j.channel_id "
             "LEFT JOIN assets a ON a.episode_id=j.episode_id WHERE j.id=? AND (j.epoch<>c.epoch OR "
             "a.version>j.id OR (a.version=j.id AND a.available=0))");
        NUM(1, t->id);
        STEP();
    }
done:
    sqlite3_finalize(s);
    return media_db_end(db, rc);
}
bool podcast_store_job_update(const DownloadTask *task) {
    if (!task)
        return false;
    if (task->status == DOWNLOAD_STATUS_COMPLETED && audio_file_commit_status(task->file_path) != 1)
        return false;
    return media_db_run(job_update, (void *)task) == SQLITE_OK;
}
static int job_delete(sqlite3 *db, void *arg) {
    int id = *(int *)arg;
    sqlite3_stmt *s = NULL;
    int rc = media_db_begin(db);
    if (rc != SQLITE_OK)
        return rc;
    PREP("INSERT OR IGNORE INTO cleanup(path) SELECT path FROM jobs WHERE id=? AND status<>2");
    NUM(1, id);
    STEP();
    FIN();
    PREP("DELETE FROM jobs WHERE id=?");
    NUM(1, id);
    STEP();
done:
    sqlite3_finalize(s);
    return media_db_end(db, rc);
}
bool podcast_store_job_delete(int id) { return id > 0 && media_db_run(job_delete, &id) == SQLITE_OK; }
static int jobs_load(sqlite3 *db, void *arg) {
    job_arg_t *a = arg;
    sqlite3_stmt *s = NULL;
    int rc;
    if (a->recover) {
        rc = media_db_exec(db, "UPDATE jobs SET status=0,progress=0 WHERE status=1");
        if (rc != SQLITE_OK)
            return rc;
    }
    PREP("SELECT " JOB_FIELDS " FROM jobs j JOIN episodes e ON e.id=j.episode_id JOIN channels c ON "
         "c.id=j.channel_id WHERE j.status<2 ORDER BY j.id LIMIT 33");
    while ((rc = sqlite3_step(s)) == SQLITE_ROW) {
        if (a->count >= PODCAST_ACTIVE_JOBS) {
            rc = SQLITE_FULL;
            goto done;
        }
        read_job(s, &a->jobs[a->count++]);
    }
    if (rc == SQLITE_DONE)
        rc = SQLITE_OK;
done:
    sqlite3_finalize(s);
    return rc;
}
bool podcast_store_jobs_load(DownloadTask *out, int *count, bool recover) {
    if (!out || !count)
        return false;
    job_arg_t a = {.jobs = out, .recover = recover};
    int rc = media_db_run(jobs_load, &a);
    *count = a.count;
    return rc == SQLITE_OK;
}
static int jobs_retry(sqlite3 *db, void *arg) {
    (void)arg;
    sqlite3_stmt *s = NULL;
    int rc = media_db_begin(db);
    if (rc != SQLITE_OK)
        return rc;
    PREP("SELECT id FROM jobs WHERE status=3 AND epoch=(SELECT epoch FROM channels WHERE id=jobs.channel_id) "
         "AND NOT EXISTS(SELECT 1 FROM assets a WHERE a.episode_id=jobs.episode_id AND a.version>=jobs.id) "
         "AND NOT EXISTS(SELECT 1 FROM jobs active WHERE "
         "active.episode_id=jobs.episode_id AND active.status<2) ORDER BY id LIMIT 32");
    int ids[32], count = 0;
    while ((rc = sqlite3_step(s)) == SQLITE_ROW && count < 32)
        ids[count++] = sqlite3_column_int(s, 0);
    if (rc != SQLITE_DONE)
        goto done;
    FIN();
    for (int i = 0; i < count; i++) {
        PREP("UPDATE jobs SET status=0,progress=0 WHERE id=? AND (SELECT sum(n) FROM job_counts WHERE "
             "status<2)<32 AND NOT EXISTS(SELECT 1 FROM jobs active WHERE active.episode_id=jobs.episode_id "
             "AND active.status<2)");
        NUM(1, ids[i]);
        STEP();
        FIN();
    }
done:
    sqlite3_finalize(s);
    return media_db_end(db, rc);
}
bool podcast_store_jobs_retry(void) { return media_db_run(jobs_retry, NULL) == SQLITE_OK; }
typedef struct {
    podcast_key_t key;
    bool channel;
    int duration;
    const char *date;
} metadata_arg_t;
static int remove_content(sqlite3 *db, void *arg) {
    metadata_arg_t *a = arg;
    sqlite3_stmt *s = NULL;
    int rc = media_db_begin(db);
    if (rc != SQLITE_OK)
        return rc;
    if (a->channel) {
        /* O(1) publication fence. Physical cleanup is incremental and durable. */
        PREP("UPDATE channels SET epoch=epoch+1,local_count=0 WHERE id=?");
        TXT(1, a->key.text);
        STEP();
        FIN();
        PREP("INSERT OR IGNORE INTO cleanup_channels(channel_id) SELECT id FROM channels WHERE id=?");
        TXT(1, a->key.text);
        STEP();
    } else {
        PREP(
            "INSERT OR IGNORE INTO cleanup(path) SELECT path FROM assets WHERE episode_id=? AND available=1");
        TXT(1, a->key.text);
        STEP();
        FIN();
        PREP("UPDATE assets SET available=0,version=max(version,coalesce((SELECT max(id) FROM jobs WHERE "
             "episode_id=?),version)) WHERE episode_id=?");
        TXT(1, a->key.text);
        TXT(2, a->key.text);
        STEP();
    }

done:
    sqlite3_finalize(s);
    return media_db_end(db, rc);
}
bool podcast_store_remove_episode(podcast_key_t key) {
    metadata_arg_t a = {.key = key};
    return media_db_run(remove_content, &a) == SQLITE_OK;
}
bool podcast_store_remove_channel(podcast_key_t key) {
    metadata_arg_t a = {.key = key, .channel = true};
    return media_db_run(remove_content, &a) == SQLITE_OK;
}
static int update_metadata(sqlite3 *db, void *arg) {
    metadata_arg_t *a = arg;
    sqlite3_stmt *s = NULL;
    int rc = media_db_begin(db);
    if (rc != SQLITE_OK)
        return rc;
    PREP("UPDATE episodes SET duration=CASE WHEN ?>0 THEN ? ELSE duration END,pub_date=CASE WHEN ?<>'' THEN "
         "? ELSE pub_date END WHERE id=?");
    NUM(1, a->duration);
    NUM(2, a->duration);
    TXT(3, a->date);
    TXT(4, a->date);
    TXT(5, a->key.text);
    STEP();
    FIN();
    PREP("UPDATE assets SET duration=CASE WHEN ?>0 THEN ? ELSE duration END,pub_sort=CASE WHEN ?<>'' THEN ? "
         "ELSE pub_sort END WHERE episode_id=?");
    NUM(1, a->duration);
    NUM(2, a->duration);
    TXT(3, a->date);
    NUM(4, pub_order(a->date));
    TXT(5, a->key.text);
    STEP();
done:
    sqlite3_finalize(s);
    return media_db_end(db, rc);
}
bool podcast_store_update_metadata(podcast_key_t key, int duration, const char *date) {
    metadata_arg_t a = {.key = key, .duration = duration, .date = date};
    return media_db_run(update_metadata, &a) == SQLITE_OK;
}
typedef struct {
    podcast_key_t episode, channel;
    int position, duration, completed, total, percent;
    int64_t updated;
    bool found;
} progress_arg_t;
static int progress_get(sqlite3 *db, void *arg) {
    progress_arg_t *a = arg;
    sqlite3_stmt *s = NULL;
    int rc;
    PREP("SELECT position,completed,updated FROM progress WHERE episode_id=?");
    TXT(1, a->episode.text);
    rc = sqlite3_step(s);
    if (rc == SQLITE_ROW) {
        a->position = sqlite3_column_int(s, 0);
        a->completed = sqlite3_column_int(s, 1);
        a->updated = sqlite3_column_int64(s, 2);
        a->found = true;
        rc = SQLITE_OK;
    } else if (rc == SQLITE_DONE)
        rc = SQLITE_OK;
done:
    sqlite3_finalize(s);
    return rc;
}
bool podcast_store_progress_get(podcast_key_t episode, int *position, bool *completed, int64_t *updated) {
    progress_arg_t a = {.episode = episode};
    int rc = media_db_run(progress_get, &a);
    if (position)
        *position = a.position;
    if (completed)
        *completed = a.completed != 0;
    if (updated)
        *updated = a.updated;
    return rc == SQLITE_OK && a.found;
}
static int progress_set(sqlite3 *db, void *arg) {
    progress_arg_t *a = arg;
    sqlite3_stmt *s = NULL;
    int rc;
    PREP("INSERT INTO progress(episode_id,channel_id,position,completed,updated) VALUES(?,?,?,?,?) ON "
         "CONFLICT(episode_id) DO UPDATE SET position=CASE WHEN ?>=0 THEN excluded.position ELSE "
         "progress.position END,completed=CASE WHEN ?>=0 THEN ? WHEN ?>0 AND ?>=30 AND CAST(? AS "
         "INTEGER)*10>=CAST(? AS INTEGER)*9 THEN 1 ELSE progress.completed END,updated=excluded.updated");
    TXT(1, a->episode.text);
    TXT(2, a->channel.text);
    NUM(3, a->position < 0 ? 0 : a->position);
    NUM(4, a->completed > 0 || (a->completed < 0 && a->duration > 0 && a->position >= 30 &&
                                (int64_t)a->position * 10 >= (int64_t)a->duration * 9));
    NUM(5, time(NULL));
    NUM(6, a->position);
    NUM(7, a->completed);
    NUM(8, a->completed);
    NUM(9, a->duration);
    NUM(10, a->position);
    NUM(11, a->position);
    NUM(12, a->duration);
    STEP();
done:
    sqlite3_finalize(s);
    return rc;
}
bool podcast_store_progress_set(podcast_key_t episode, podcast_key_t channel, int position, int duration,
                                int completed) {
    progress_arg_t a = {.episode = episode,
                        .channel = channel,
                        .position = position,
                        .duration = duration,
                        .completed = completed};
    return media_db_run(progress_set, &a) == SQLITE_OK;
}
static int channel_progress(sqlite3 *db, void *arg) {
    progress_arg_t *a = arg;
    sqlite3_stmt *s = NULL;
    int rc;
    PREP("SELECT count(*) FROM progress WHERE channel_id=? AND completed=1");
    TXT(1, a->channel.text);
    rc = sqlite3_step(s);
    if (rc == SQLITE_ROW) {
        int64_t n = sqlite3_column_int64(s, 0);
        a->percent = a->total > 0 ? (int)(n * 100 / a->total) : 0;
        if (a->percent > 100)
            a->percent = 100;
        rc = SQLITE_OK;
    }
done:
    sqlite3_finalize(s);
    return rc;
}
int podcast_store_channel_progress(podcast_key_t channel, int total) {
    progress_arg_t a = {.channel = channel, .total = total};
    return media_db_run(channel_progress, &a) == SQLITE_OK ? a.percent : 0;
}
typedef struct {
    const podcast_key_t *input;
    podcast_key_t *output;
    int count, index;
} queue_arg_t;
static int queue_save(sqlite3 *db, void *arg) {
    queue_arg_t *a = arg;
    sqlite3_stmt *s = NULL;
    int rc = media_db_begin(db);
    if (rc != SQLITE_OK)
        return rc;
    rc = media_db_exec(db, "DELETE FROM playlist_items WHERE playlist_id=1");
    if (rc != SQLITE_OK)
        goto done;
    PREP("INSERT INTO playlist_items(playlist_id,episode_id,sort_key) VALUES(1,?,?)");
    for (int i = 0; i < a->count; i++) {
        TXT(1, a->input[i].text);
        NUM(2, (int64_t)i * 1024);
        STEP();
        sqlite3_reset(s);
        sqlite3_clear_bindings(s);
    }
    FIN();
    PREP("UPDATE player_state SET queue_index=? WHERE id=1");
    NUM(1, a->index);
    STEP();
done:
    sqlite3_finalize(s);
    return media_db_end(db, rc);
}
bool podcast_store_queue_save(const podcast_key_t *keys, int count, int index) {
    if (count < 0 || count > 512 || (count && (!keys || index < 0 || index >= count)) ||
        (!count && index != 0))
        return false;
    queue_arg_t a = {.input = keys, .count = count, .index = index};
    return media_db_run(queue_save, &a) == SQLITE_OK;
}
static int queue_load(sqlite3 *db, void *arg) {
    queue_arg_t *a = arg;
    sqlite3_stmt *s = NULL;
    int rc;
    PREP("SELECT count(*) FROM playlist_items WHERE playlist_id=1");
    rc = sqlite3_step(s);
    if (rc != SQLITE_ROW)
        goto done;
    a->count = sqlite3_column_int(s, 0);
    if (a->count > 512) {
        rc = SQLITE_TOOBIG;
        goto done;
    }
    FIN();
    if (a->count) {
        a->output = calloc((size_t)a->count, sizeof(*a->output));
        if (!a->output) {
            rc = SQLITE_NOMEM;
            goto done;
        }
    }
    PREP("SELECT episode_id FROM playlist_items WHERE playlist_id=1 ORDER BY sort_key,item_id");
    int used = 0;
    while ((rc = sqlite3_step(s)) == SQLITE_ROW && used < a->count)
        a->output[used++] = podcast_key_parse(col_text(s, 0));
    if (rc != SQLITE_DONE)
        goto done;
    FIN();
    PREP("SELECT queue_index FROM player_state WHERE id=1");
    rc = sqlite3_step(s);
    if (rc == SQLITE_ROW) {
        a->index = sqlite3_column_int(s, 0);
        if (a->index < 0 || a->index >= a->count)
            a->index = 0;
        rc = SQLITE_OK;
    }
done:
    sqlite3_finalize(s);
    if (rc != SQLITE_OK) {
        free(a->output);
        a->output = NULL;
    }
    return rc;
}
static int queue_index(sqlite3 *db, void *arg) {
    sqlite3_stmt *s = NULL;
    int rc;
    PREP("UPDATE player_state SET queue_index=? WHERE id=1 AND ? >= 0 AND ? < (SELECT count(*) FROM "
         "playlist_items WHERE playlist_id=1)");
    int index = *(int *)arg;
    NUM(1, index);
    NUM(2, index);
    NUM(3, index);
    STEP();
    if (sqlite3_changes(db) != 1)
        rc = SQLITE_RANGE;
done:
    sqlite3_finalize(s);
    return rc;
}
bool podcast_store_queue_index(int index) { return media_db_run(queue_index, &index) == SQLITE_OK; }
bool podcast_store_queue_load(podcast_key_t **keys, int *count, int *index) {
    queue_arg_t a = {0};
    if (!keys || !count || !index)
        return false;
    int rc = media_db_run(queue_load, &a);
    *keys = a.output;
    *count = a.count;
    *index = a.index;
    return rc == SQLITE_OK;
}
static int cleanup_batch(sqlite3 *db, void *arg) {
    int budget = *(int *)arg;
    sqlite3_stmt *s = NULL;
    int rc;
    for (int i = 0; i < budget; i++) {
        /* Move one obsolete channel asset to the path cleanup queue per pass.
         * The epoch index avoids touching every episode during UI deletion. */
        rc = media_db_begin(db);
        if (rc != SQLITE_OK)
            goto done;
        /* The two statements must target the SAME stale asset: ORDER BY
         * channel_id,episode_id makes both LIMIT-1 subqueries deterministic and
         * identical (episode_id is the assets PK), so the queued path and the
         * availability flip can never refer to different rows. */
        rc = media_db_exec(
            db, "INSERT OR IGNORE INTO cleanup(path) SELECT a.path FROM assets a JOIN cleanup_channels g ON "
                "g.channel_id=a.channel_id "
                "JOIN channels c ON c.id=a.channel_id WHERE a.epoch<c.epoch AND a.available=1 ORDER BY "
                "a.channel_id,a.episode_id LIMIT 1;");
        if (rc == SQLITE_OK)
            rc = media_db_exec(
                db, "UPDATE assets SET available=0 WHERE episode_id=(SELECT a.episode_id FROM assets a JOIN "
                    "cleanup_channels g ON g.channel_id=a.channel_id "
                    "JOIN channels c ON c.id=a.channel_id WHERE a.epoch<c.epoch AND a.available=1 ORDER BY "
                    "a.channel_id,a.episode_id LIMIT 1);");
        if (rc == SQLITE_OK)
            rc = media_db_exec(db, "DELETE FROM cleanup_channels WHERE channel_id=(SELECT g.channel_id FROM "
                                   "cleanup_channels g JOIN channels c ON c.id=g.channel_id "
                                   "WHERE NOT EXISTS(SELECT 1 FROM assets a WHERE a.channel_id=g.channel_id "
                                   "AND a.epoch<c.epoch AND a.available=1) LIMIT 1);");
        rc = media_db_end(db, rc);
        if (rc != SQLITE_OK)
            goto done;
        PREP("SELECT path FROM cleanup LIMIT 1");
        rc = sqlite3_step(s);
        if (rc == SQLITE_DONE) {
            rc = SQLITE_OK;
            goto done;
        }
        if (rc != SQLITE_ROW)
            goto done;
        char path[512];
        text_copy(s, 0, path, sizeof(path));
        FIN();
        if (strncmp(path, PODCAST_AUDIO_DIR "/", strlen(PODCAST_AUDIO_DIR) + 1) || strstr(path, "..") ||
            strchr(path, '\\')) {
            rc = SQLITE_CORRUPT;
            goto done;
        }
        char side[540];
        const char *suffixes[] = {"", ".commit", ".idx"};
        for (unsigned j = 0; j < 3; j++) {
            snprintf(side, sizeof(side), "%s%s", path, suffixes[j]);
            if (unlink(side) && errno != ENOENT) {
                rc = SQLITE_IOERR_DELETE;
                goto done;
            }
        }
        size_t len = strlen(path);
        if (len > 4 && !strcmp(path + len - 4, ".aac")) {
            snprintf(side, sizeof(side), "%.*s.m4a", (int)(len - 4), path);
            if (unlink(side) && errno != ENOENT) {
                rc = SQLITE_IOERR_DELETE;
                goto done;
            }
        }
        PREP("DELETE FROM cleanup WHERE path=?");
        TXT(1, path);
        STEP();
        FIN();
    }
    rc = SQLITE_OK;
done:
    sqlite3_finalize(s);
    return rc;
}
bool podcast_store_cleanup(int budget) {
    return budget > 0 && budget <= 8 && media_db_run(cleanup_batch, &budget) == SQLITE_OK;
}

static int library_count(sqlite3 *db, void *arg) {
    sqlite3_stmt *s = NULL;
    int rc;
    PREP("SELECT coalesce(sum(local_count),0) FROM channels");
    rc = sqlite3_step(s);
    if (rc == SQLITE_ROW) {
        *(int *)arg = sqlite3_column_int(s, 0);
        rc = SQLITE_OK;
    }
done:
    sqlite3_finalize(s);
    return rc;
}
int podcast_store_library_count(void) {
    int count = 0;
    return media_db_run(library_count, &count) == SQLITE_OK ? count : 0;
}
