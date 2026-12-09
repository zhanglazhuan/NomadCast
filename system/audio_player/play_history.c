#include "play_history.h"
#include "mbedtls/sha256.h"
#include "media_db.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef ESP_PLATFORM
#include "esp_random.h"
#endif
#define PREP(sql)                                                                                            \
    do {                                                                                                     \
        rc = sqlite3_prepare_v2(db, sql, -1, &s, NULL);                                                      \
        if (rc != SQLITE_OK)                                                                                 \
            goto done;                                                                                       \
    } while (0)
#define TEXT(i, v)                                                                                           \
    do {                                                                                                     \
        rc = sqlite3_bind_text(s, i, v, -1, SQLITE_TRANSIENT);                                               \
        if (rc != SQLITE_OK)                                                                                 \
            goto done;                                                                                       \
    } while (0)
#define NUMBER(i, v)                                                                                         \
    do {                                                                                                     \
        rc = sqlite3_bind_int64(s, i, (sqlite3_int64)(v));                                                   \
        if (rc != SQLITE_OK)                                                                                 \
            goto done;                                                                                       \
    } while (0)
#define EXECUTE()                                                                                            \
    do {                                                                                                     \
        rc = sqlite3_step(s);                                                                                \
        if (rc == SQLITE_DONE)                                                                               \
            rc = SQLITE_OK;                                                                                  \
        if (rc != SQLITE_OK)                                                                                 \
            goto done;                                                                                       \
    } while (0)
#define FINISH()                                                                                             \
    do {                                                                                                     \
        sqlite3_finalize(s);                                                                                 \
        s = NULL;                                                                                            \
    } while (0)
typedef struct {
    char path[512], token[48];
    int64_t last_ms, saved_at_ms, heard_ms, started_wall;
    int64_t checkpoint;
    bool playing, closed, dirty;
} play_history_ctx_t;
static play_history_ctx_t s_play_history_ctx;
static struct {
    char path[512];
    int64_t byte;
    int sec;
    bool dirty;
} s_resume_pending;
static void retry_resume(void);
typedef struct {
    const char *path;
    int64_t byte;
    int sec;
    int offset, count, total;
    int64_t cursor;
    bool keyset, previous;
    play_history_entry_t *rows;
    bool found;
} resume_arg_t;
static const char *text(sqlite3_stmt *s, int col) {
    const unsigned char *p = sqlite3_column_text(s, col);
    return p ? (const char *)p : "";
}
static int upsert_resume(sqlite3 *db, void *arg) {
    resume_arg_t *a = arg;
    sqlite3_stmt *s = NULL;
    int rc;
    PREP("INSERT INTO audio_resume(path,resume_byte,resume_sec,updated_seq,updated_wall,title) "
         "VALUES(?1,?2,?3,coalesce((SELECT max(updated_seq)+1 FROM audio_resume),1),?4,"
         "coalesce((SELECT e.title FROM assets a JOIN episodes e ON e.id=a.episode_id WHERE a.path=?1),'')) "
         "ON CONFLICT(path) DO "
         "UPDATE SET "
         "resume_byte=excluded.resume_byte,resume_sec=excluded.resume_sec,updated_seq=excluded.updated_seq,"
         "updated_wall=excluded.updated_wall,title=CASE WHEN excluded.title<>'' THEN excluded.title ELSE "
         "audio_resume.title END");
    TEXT(1, a->path);
    NUMBER(2, a->byte);
    NUMBER(3, a->sec);
    NUMBER(4, time(NULL));
    EXECUTE();
done:
    sqlite3_finalize(s);
    return rc;
}
void play_history_init(void) {
    media_db_init();
    media_db_add_resume_hook(play_history_save);
}
void play_history_upsert(const char *path, int64_t byte, int sec) {
    if (!path || !path[0] || strlen(path) >= 512 || byte < 0 || sec < 0)
        return;
    resume_arg_t a = {.path = path, .byte = byte, .sec = sec};
    if (media_db_run(upsert_resume, &a) == SQLITE_OK) {
        if (!strcmp(s_resume_pending.path, path))
            s_resume_pending.dirty = false;
    } else {
        snprintf(s_resume_pending.path, sizeof(s_resume_pending.path), "%s", path);
        s_resume_pending.byte = byte;
        s_resume_pending.sec = sec;
        s_resume_pending.dirty = true;
    }
}
void play_history_remove(const char *path) { /* Completion resets resume, retaining the listening history. */
    play_history_upsert(path, 0, 0);
}
static void read_resume(sqlite3_stmt *s, play_history_entry_t *out) {
    memset(out, 0, sizeof(*out));
    snprintf(out->path, sizeof(out->path), "%s", text(s, 0));
    out->resume_byte = sqlite3_column_int64(s, 1);
    out->resume_sec = sqlite3_column_int(s, 2);
    out->last_updated = sqlite3_column_int64(s, 3);
    snprintf(out->title, sizeof(out->title), "%s", text(s, 4));
    out->order = sqlite3_column_int64(s, 5);
}
static int get_resume(sqlite3 *db, void *arg) {
    resume_arg_t *a = arg;
    sqlite3_stmt *s = NULL;
    int rc;
    PREP("SELECT r.path,r.resume_byte,r.resume_sec,r.updated_wall,r.title,r.updated_seq FROM audio_resume r "
         "WHERE r.path=?");
    TEXT(1, a->path);
    rc = sqlite3_step(s);
    if (rc == SQLITE_ROW) {
        if (a->rows)
            read_resume(s, a->rows);
        a->found = true;
        rc = SQLITE_OK;
    } else if (rc == SQLITE_DONE)
        rc = SQLITE_OK;
done:
    sqlite3_finalize(s);
    return rc;
}
bool play_history_find(const char *path, play_history_entry_t *out) {
    resume_arg_t a = {.path = path, .rows = out};
    return path && media_db_run(get_resume, &a) == SQLITE_OK && a.found;
}
static int get_page(sqlite3 *db, void *arg) {
    resume_arg_t *a = arg;
    sqlite3_stmt *s = NULL;
    int rc;
    PREP("SELECT recent_count FROM statistics WHERE id=1");
    rc = sqlite3_step(s);
    if (rc != SQLITE_ROW)
        goto done;
    a->total = sqlite3_column_int(s, 0);
    FINISH();
    if (!a->rows) {
        rc = SQLITE_OK;
        goto done;
    }
    char sql[768];
    snprintf(
        sql, sizeof(sql),
        "SELECT r.path,r.resume_byte,r.resume_sec,r.updated_wall,r.title,r.updated_seq FROM audio_resume r "
        "%s ORDER BY r.updated_seq %s,r.path LIMIT ?1 OFFSET ?2",
        a->keyset && a->cursor ? (a->previous ? "WHERE r.updated_seq>?3" : "WHERE r.updated_seq<?3") : "",
        a->previous ? "ASC" : "DESC");
    PREP(sql);
    NUMBER(1, a->count);
    NUMBER(2, a->keyset ? 0 : a->offset);
    if (a->keyset && a->cursor)
        NUMBER(3, a->cursor);
    int used = 0;
    while ((rc = sqlite3_step(s)) == SQLITE_ROW && used < a->count)
        read_resume(s, &a->rows[used++]);
    a->count = used;
    if (a->previous && used > 1) {
        play_history_entry_t *temp = malloc(sizeof(*temp));
        if (!temp) {
            rc = SQLITE_NOMEM;
            goto done;
        }
        for (int i = 0; i < used / 2; i++) {
            *temp = a->rows[i];
            a->rows[i] = a->rows[used - 1 - i];
            a->rows[used - 1 - i] = *temp;
        }
        free(temp);
    }
    if (rc == SQLITE_DONE)
        rc = SQLITE_OK;
done:
    sqlite3_finalize(s);
    return rc;
}
int play_history_count(void) {
    resume_arg_t a = {0};
    return media_db_run(get_page, &a) == SQLITE_OK ? a.total : 0;
}
bool play_history_page(int offset, play_history_entry_t *out, int *count, int *total) {
    if (offset < 0 || !out || !count || !total)
        return false;
    resume_arg_t a = {.offset = offset, .count = 20, .rows = out};
    int rc = media_db_run(get_page, &a);
    *count = a.count;
    *total = a.total;
    return rc == SQLITE_OK;
}
bool play_history_cursor_page(int64_t cursor, bool previous, play_history_entry_t *out, int *count,
                              int *total) {
    if (!out || !count || !total)
        return false;
    resume_arg_t a = {.cursor = cursor, .keyset = true, .previous = previous, .count = 20, .rows = out};
    int rc = media_db_run(get_page, &a);
    *count = a.count;
    *total = a.total;
    return rc == SQLITE_OK;
}
bool play_history_get(int index, play_history_entry_t *out) {
    if (index < 0 || !out)
        return false;
    resume_arg_t a = {.offset = index, .count = 1, .rows = out};
    return media_db_run(get_page, &a) == SQLITE_OK && a.count == 1;
}
static int save_session(sqlite3 *db, void *arg) {
    play_history_ctx_t *a = arg;
    sqlite3_stmt *s = NULL;
    int rc = media_db_begin(db);
    if (rc != SQLITE_OK)
        return rc;
    PREP("INSERT INTO audio_sessions(path,token,started_wall) VALUES(?,?,?) ON CONFLICT(token) DO NOTHING");
    TEXT(1, a->path);
    TEXT(2, a->token);
    NUMBER(3, a->started_wall);
    EXECUTE();
    FINISH();
    PREP("SELECT checkpoint,heard_ms FROM audio_sessions WHERE token=?");
    TEXT(1, a->token);
    rc = sqlite3_step(s);
    if (rc != SQLITE_ROW)
        goto done;
    int64_t seq = sqlite3_column_int64(s, 0), heard = sqlite3_column_int64(s, 1);
    FINISH();
    if (a->checkpoint > seq) {
        int64_t delta = a->heard_ms > heard ? a->heard_ms - heard : 0;
        PREP("UPDATE statistics SET heard_ms=heard_ms+? WHERE id=1");
        NUMBER(1, delta);
        EXECUTE();
        FINISH();
        PREP("UPDATE audio_sessions SET checkpoint=?,heard_ms=?,closed=? WHERE token=?");
        NUMBER(1, a->checkpoint);
        NUMBER(2, a->heard_ms);
        NUMBER(3, a->closed);
        TEXT(4, a->token);
        EXECUTE();
    }
done:
    sqlite3_finalize(s);
    return media_db_end(db, rc);
}
static void retry_resume(void) {
    if (!s_resume_pending.dirty)
        return;
    resume_arg_t a = {
        .path = s_resume_pending.path, .byte = s_resume_pending.byte, .sec = s_resume_pending.sec};
    if (media_db_run(upsert_resume, &a) == SQLITE_OK)
        s_resume_pending.dirty = false;
}
void play_history_reset(void) {
    memset(&s_play_history_ctx, 0, sizeof(s_play_history_ctx));
    memset(&s_resume_pending, 0, sizeof(s_resume_pending));
}
void play_history_save(void) {
    retry_resume();
    play_history_ctx_t *a = &s_play_history_ctx;
    if (a->dirty && media_db_run(save_session, a) == SQLITE_OK)
        a->dirty = false;
}
static void make_token(char *out, size_t size) {
    unsigned char bytes[16];
#ifdef ESP_PLATFORM
    esp_fill_random(bytes, sizeof(bytes));
#else
    for (unsigned i = 0; i < sizeof(bytes); i++)
        bytes[i] = (unsigned char)rand();
#endif
    if (size < 33)
        return;
    for (unsigned i = 0; i < sizeof(bytes); i++)
        snprintf(out + i * 2, 3, "%02x", bytes[i]);
}
void play_history_tick(const char *path, bool playing, int64_t now) {
    char normalized[80];
    if (path && strlen(path) >= sizeof(s_play_history_ctx.path)) {
        unsigned char digest[32];
        if (mbedtls_sha256((const unsigned char *)path, strlen(path), digest, 0) != 0)
            return;
        memcpy(normalized, "stream-", 7);
        for (unsigned i = 0; i < 32; i++)
            snprintf(normalized + 7 + i * 2, 3, "%02x", digest[i]);
        path = normalized;
    }
    play_history_ctx_t *a = &s_play_history_ctx;
    if (a->path[0] && a->playing && now >= a->last_ms) {
        a->heard_ms += now - a->last_ms;
        a->dirty = true;
    }
    a->last_ms = now;
    if (path && path[0] && playing && (a->closed || strcmp(path, a->path))) {
        if (a->path[0]) {
            a->closed = true;
            a->checkpoint++;
            a->dirty = true;
            play_history_save();
            if (a->dirty) {
                a->playing = false;
                return;
            }
        }
        memset(a, 0, sizeof(*a));
        snprintf(a->path, sizeof(a->path), "%s", path);
        make_token(a->token, sizeof(a->token));
        a->last_ms = now;
        a->saved_at_ms = now;
        a->started_wall = time(NULL);
    }
    bool stopped = a->playing && !playing;
    a->playing = playing;
    if (a->path[0] && (stopped || ((playing || a->dirty) && now - a->saved_at_ms >= 15000))) {
        a->checkpoint++;
        a->dirty = true;
        play_history_save();
        a->saved_at_ms = now;
    }
}
void play_history_session_end(int64_t now) {
    play_history_tick(NULL, false, now);
    play_history_ctx_t *a = &s_play_history_ctx;
    if (a->path[0] && !a->closed) {
        a->closed = true;
        a->checkpoint++;
        a->dirty = true;
        play_history_save();
    }
}
static int total_time(sqlite3 *db, void *arg) {
    sqlite3_stmt *s = NULL;
    int rc;
    PREP("SELECT heard_ms FROM statistics WHERE id=1");
    rc = sqlite3_step(s);
    if (rc == SQLITE_ROW) {
        *(int64_t *)arg = sqlite3_column_int64(s, 0);
        rc = SQLITE_OK;
    }
done:
    sqlite3_finalize(s);
    return rc;
}
int64_t play_history_total_ms(void) {
    int64_t total = 0;
    return media_db_run(total_time, &total) == SQLITE_OK ? total : 0;
}
