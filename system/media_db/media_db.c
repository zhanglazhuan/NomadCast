#include "media_db.h"
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <direct.h>
#endif
#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "ff.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#endif

typedef struct {
    sqlite3 *database;
    bool suspended;
#ifdef ESP_PLATFORM
    QueueHandle_t requests;
    SemaphoreHandle_t admission;
    TaskHandle_t owner;
#endif
} media_db_ctx_t;
static media_db_ctx_t s_media_db_ctx;

bool media_db_prepare_dir(const char *path) {
    char copy[512];
    if (!path || !path[0] || strlen(path) >= sizeof(copy))
        return false;
    strcpy(copy, path);
    for (char *p = copy + 1;; ++p) {
        if (*p != '/' && *p)
            continue;
        char saved = *p;
        *p = 0;
#ifdef _WIN32
        int rc = _mkdir(copy);
#else
        int rc = mkdir(copy, 0755);
#endif
        if (rc && errno != EEXIST)
            return false;
        struct stat st;
        if (stat(copy, &st) || !S_ISDIR(st.st_mode))
            return false;
        *p = saved;
        if (!saved)
            return true;
    }
}
int media_db_exec(sqlite3 *db, const char *sql) {
    char *error = NULL;
    int rc = sqlite3_exec(db, sql, NULL, NULL, &error);
    if (rc != SQLITE_OK)
        printf("[media_db] SQL error %d: %s\n", rc, error ? error : "allocation failure");
    sqlite3_free(error);
    return rc;
}
int media_db_begin(sqlite3 *db) { return media_db_exec(db, "BEGIN IMMEDIATE"); }
int media_db_end(sqlite3 *db, int rc) {
    if (rc == SQLITE_OK) {
        rc = media_db_exec(db, "COMMIT");
        if (rc == SQLITE_OK)
            return rc;
    }
    media_db_exec(db, "ROLLBACK");
    return rc;
}
static const char *s_media_schema =
    "CREATE TABLE channels(id TEXT PRIMARY KEY,provider_id TEXT NOT NULL DEFAULT '0',title TEXT NOT NULL "
    "DEFAULT '',artist TEXT NOT NULL DEFAULT '',feed_url TEXT NOT NULL DEFAULT '',artwork_url TEXT NOT NULL "
    "DEFAULT '',genre TEXT NOT NULL DEFAULT '',category INTEGER NOT NULL DEFAULT 0,epoch INTEGER NOT NULL "
    "DEFAULT 0,local_count INTEGER NOT NULL DEFAULT 0 CHECK(local_count>=0));"
    "CREATE TABLE episodes(id TEXT PRIMARY KEY,channel_id TEXT NOT NULL REFERENCES channels(id),title TEXT "
    "NOT NULL,audio_url TEXT NOT NULL DEFAULT '',pub_date TEXT NOT NULL DEFAULT '',duration INTEGER NOT NULL "
    "DEFAULT 0);"
    "CREATE INDEX episode_order ON episodes(channel_id,pub_date DESC,id DESC);"
    "CREATE TABLE jobs(id INTEGER PRIMARY KEY AUTOINCREMENT,episode_id TEXT NOT NULL REFERENCES "
    "episodes(id),channel_id TEXT NOT NULL REFERENCES channels(id),epoch INTEGER NOT NULL,status INTEGER NOT "
    "NULL CHECK(status BETWEEN 0 AND 3),progress INTEGER NOT NULL DEFAULT 0,duration INTEGER NOT NULL "
    "DEFAULT 0,created INTEGER NOT NULL,path TEXT NOT NULL,audio_url TEXT NOT NULL);"
    "CREATE INDEX jobs_status ON jobs(status,id);"
    "CREATE UNIQUE INDEX jobs_active ON jobs(episode_id) WHERE status IN (0,1);"
    "CREATE TABLE job_counts(status INTEGER PRIMARY KEY,n INTEGER NOT NULL DEFAULT 0);INSERT INTO "
    "job_counts(status) VALUES(0),(1),(2),(3);"
    "CREATE TRIGGER job_insert AFTER INSERT ON jobs BEGIN UPDATE job_counts SET n=n+1 WHERE "
    "status=new.status;END;"
    "CREATE TRIGGER job_delete AFTER DELETE ON jobs BEGIN UPDATE job_counts SET n=n-1 WHERE "
    "status=old.status;END;"
    "CREATE TRIGGER job_update AFTER UPDATE OF status ON jobs WHEN old.status<>new.status BEGIN UPDATE "
    "job_counts SET n=n-1 WHERE status=old.status;UPDATE job_counts SET n=n+1 WHERE status=new.status;END;"
    "CREATE TABLE assets(episode_id TEXT PRIMARY KEY REFERENCES episodes(id),channel_id TEXT NOT NULL,epoch "
    "INTEGER NOT NULL,version INTEGER NOT NULL,path TEXT NOT NULL,available INTEGER NOT NULL,downloaded_seq "
    "INTEGER NOT NULL,pub_sort INTEGER NOT NULL DEFAULT 0,duration INTEGER NOT NULL DEFAULT 0);"
    "CREATE UNIQUE INDEX assets_path ON assets(path);"
    "CREATE INDEX assets_channel ON assets(channel_id,available,epoch,episode_id);"
    "CREATE INDEX assets_pub ON assets(channel_id,available,epoch,pub_sort DESC,episode_id DESC);"
    "CREATE INDEX assets_duration ON assets(channel_id,available,epoch,duration DESC,episode_id DESC);"
    "CREATE INDEX assets_download ON assets(channel_id,available,downloaded_seq DESC,episode_id DESC);"
    "CREATE TRIGGER asset_insert AFTER INSERT ON assets WHEN new.available=1 BEGIN UPDATE channels SET "
    "local_count=local_count+1 WHERE id=new.channel_id AND epoch=new.epoch;END;"
    "CREATE TRIGGER asset_update AFTER UPDATE OF available,epoch,channel_id ON assets BEGIN "
    "UPDATE channels SET local_count=local_count-1 WHERE id=old.channel_id AND epoch=old.epoch AND "
    "old.available=1;"
    "UPDATE channels SET local_count=local_count+1 WHERE id=new.channel_id AND epoch=new.epoch AND "
    "new.available=1;END;"
    "CREATE TRIGGER asset_delete AFTER DELETE ON assets WHEN old.available=1 BEGIN UPDATE channels SET "
    "local_count=local_count-1 WHERE id=old.channel_id AND epoch=old.epoch;END;"
    "CREATE TABLE progress(episode_id TEXT PRIMARY KEY REFERENCES episodes(id),channel_id TEXT NOT "
    "NULL,position INTEGER NOT NULL DEFAULT 0,completed INTEGER NOT NULL DEFAULT 0,updated INTEGER NOT NULL "
    "DEFAULT 0);"
    "CREATE INDEX progress_channel ON progress(channel_id,completed);"
    "CREATE TABLE playlists(id INTEGER PRIMARY KEY AUTOINCREMENT,name TEXT NOT NULL);"
    "INSERT INTO playlists(id,name) VALUES(1,'Now playing');"
    "CREATE TABLE playlist_items(item_id INTEGER PRIMARY KEY AUTOINCREMENT,playlist_id INTEGER NOT NULL "
    "REFERENCES playlists(id),episode_id TEXT NOT NULL REFERENCES episodes(id),sort_key INTEGER NOT NULL);"
    "CREATE INDEX playlist_order ON playlist_items(playlist_id,sort_key,item_id);"
    "CREATE TABLE player_state(id INTEGER PRIMARY KEY CHECK(id=1),queue_index INTEGER NOT NULL DEFAULT "
    "0);INSERT INTO player_state(id) VALUES(1);"
    "CREATE TABLE cleanup(path TEXT PRIMARY KEY);"
    "CREATE TABLE cleanup_channels(channel_id TEXT PRIMARY KEY REFERENCES channels(id));"
    "CREATE INDEX assets_gc ON assets(channel_id,epoch,available,episode_id);"
    "CREATE TABLE audio_resume(path TEXT PRIMARY KEY,resume_byte INTEGER NOT NULL,resume_sec INTEGER NOT "
    "NULL,title TEXT NOT NULL DEFAULT '',updated_seq INTEGER NOT NULL,updated_wall INTEGER NOT NULL);"
    "CREATE INDEX audio_recent ON audio_resume(updated_seq DESC,path);"
    "CREATE TABLE audio_sessions(id INTEGER PRIMARY KEY AUTOINCREMENT,path TEXT NOT NULL,token TEXT NOT NULL "
    "UNIQUE,started_wall "
    "INTEGER NOT NULL,heard_ms INTEGER NOT NULL DEFAULT 0,checkpoint INTEGER NOT NULL DEFAULT 0,closed "
    "INTEGER NOT NULL DEFAULT 0);"
    "CREATE INDEX sessions_recent ON audio_sessions(id DESC);"
    "CREATE INDEX sessions_path ON audio_sessions(path,id DESC);"
    "CREATE TABLE statistics(id INTEGER PRIMARY KEY CHECK(id=1),heard_ms INTEGER NOT NULL DEFAULT "
    "0,recent_count INTEGER NOT NULL DEFAULT 0);INSERT "
    "INTO statistics(id) VALUES(1);"
    "CREATE TRIGGER resume_insert AFTER INSERT ON audio_resume BEGIN UPDATE statistics SET "
    "recent_count=recent_count+1 WHERE id=1;END;"
    "CREATE TRIGGER resume_delete AFTER DELETE ON audio_resume BEGIN UPDATE statistics SET "
    "recent_count=recent_count-1 WHERE id=1;END;"
    "PRAGMA application_id=0x4e434442;PRAGMA user_version=1;";
static int read_pragma(sqlite3 *db, const char *sql, int *value) {
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (rc == SQLITE_OK) {
        rc = sqlite3_step(stmt);
        if (rc == SQLITE_ROW) {
            *value = sqlite3_column_int(stmt, 0);
            rc = SQLITE_OK;
        }
    }
    sqlite3_finalize(stmt);
    return rc;
}
static int db_open(void) {
    if (s_media_db_ctx.database)
        return SQLITE_OK;
#ifdef ESP_PLATFORM
    FATFS *fs = NULL;
    DWORD clusters = 0;
    if (f_getfree("0:/", &clusters, &fs) != FR_OK || !fs)
        return SQLITE_CANTOPEN;
#endif
    if (!media_db_prepare_dir(MEDIA_DB_ROOT))
        return SQLITE_CANTOPEN;
    struct stat st;
    bool existing = stat(MEDIA_DB_PATH, &st) == 0;
    if (!existing && errno != ENOENT)
        return SQLITE_IOERR;
    if (existing && st.st_size == 0)
        return SQLITE_NOTADB;
    sqlite3 *db = NULL;
    int rc = sqlite3_open_v2(MEDIA_DB_PATH, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, "nomadcast-sd");
    if (rc != SQLITE_OK) {
        if (db)
            sqlite3_close(db);
        return rc;
    }
    sqlite3_extended_result_codes(db, 1);
    sqlite3_busy_timeout(db, 100);
    rc = media_db_exec(
        db, "PRAGMA page_size=4096;PRAGMA journal_mode=PERSIST;PRAGMA synchronous=FULL;PRAGMA "
            "foreign_keys=ON;PRAGMA cache_size=-128;PRAGMA temp_store=MEMORY;PRAGMA max_page_count=262144;");
    int version = 0, application = 0;
    if (rc == SQLITE_OK)
        rc = read_pragma(db, "PRAGMA user_version", &version);
    if (rc == SQLITE_OK)
        rc = read_pragma(db, "PRAGMA application_id", &application);
    if (rc == SQLITE_OK && existing && (version != 1 || application != 0x4e434442))
        rc = SQLITE_NOTADB;
    if (rc == SQLITE_OK && !existing) {
        rc = media_db_begin(db);
        if (rc == SQLITE_OK)
            rc = media_db_end(db, media_db_exec(db, s_media_schema));
    }
    if (rc != SQLITE_OK) {
        sqlite3_close(db);
        if (!existing) {
            unlink(MEDIA_DB_PATH);
            unlink(MEDIA_DB_PATH "-journal");
        }
        return rc;
    }
    s_media_db_ctx.database = db;
    return SQLITE_OK;
}
static int db_close(void) {
    if (!s_media_db_ctx.database)
        return SQLITE_OK;
    int rc = sqlite3_close(s_media_db_ctx.database);
    if (rc == SQLITE_OK)
        s_media_db_ctx.database = NULL;
    return rc;
}
#ifdef ESP_PLATFORM
/* SQLite allocations live in a bounded PSRAM arena budget; page-cache size
 * alone is not a total memory limit. The owner is the only allocator caller. */
typedef union {
    size_t size;
    max_align_t align;
} db_alloc_header_t;
static size_t s_db_heap_used;
#define DB_HEAP_LIMIT (1536u * 1024u)
static void *db_malloc(int n) {
    if (n <= 0 || (size_t)n > DB_HEAP_LIMIT - s_db_heap_used)
        return NULL;
    db_alloc_header_t *h = heap_caps_malloc(sizeof(*h) + (size_t)n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!h)
        return NULL;
    h->size = (size_t)n;
    s_db_heap_used += (size_t)n;
    return h + 1;
}
static void db_free(void *p) {
    if (p) {
        db_alloc_header_t *h = (db_alloc_header_t *)p - 1;
        s_db_heap_used -= h->size;
        free(h);
    }
}
static void *db_realloc(void *p, int n) {
    if (!p)
        return db_malloc(n);
    if (n <= 0) {
        db_free(p);
        return NULL;
    }
    db_alloc_header_t *h = (db_alloc_header_t *)p - 1;
    size_t old = h->size;
    if ((size_t)n > DB_HEAP_LIMIT - (s_db_heap_used - old))
        return NULL;
    db_alloc_header_t *next =
        heap_caps_realloc(h, sizeof(*h) + (size_t)n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!next)
        return NULL;
    next->size = (size_t)n;
    s_db_heap_used = s_db_heap_used - old + (size_t)n;
    return next + 1;
}
static int db_size(void *p) { return p ? (int)(((db_alloc_header_t *)p - 1)->size) : 0; }
static int db_round(int n) { return (n + 7) & ~7; }
static int db_alloc_init(void *p) {
    (void)p;
    return SQLITE_OK;
}
static void db_alloc_shutdown(void *p) { (void)p; }
typedef struct {
    media_db_operation_t operation;
    void *argument;
    SemaphoreHandle_t done;
    int result;
    bool close;
} media_db_request_t;
static void media_db_worker(void *arg) {
    (void)arg;
    media_db_request_t *request;
    for (;;) {
        if (xQueueReceive(s_media_db_ctx.requests, &request, portMAX_DELAY) != pdTRUE)
            continue;
        if (request->close)
            request->result = db_close();
        else {
            request->result = db_open();
            if (request->result == SQLITE_OK)
                request->result = request->operation(s_media_db_ctx.database, request->argument);
        }
        xSemaphoreGive(request->done);
    }
}
bool media_db_init(void) {
    if (s_media_db_ctx.requests)
        return true;
    sqlite3_mem_methods allocator = {db_malloc, db_free,       db_realloc,        db_size,
                                     db_round,  db_alloc_init, db_alloc_shutdown, NULL};
    if (sqlite3_config(SQLITE_CONFIG_MALLOC, &allocator) != SQLITE_OK)
        return false;
    s_media_db_ctx.admission = xSemaphoreCreateMutex();
    s_media_db_ctx.requests = xQueueCreate(8, sizeof(media_db_request_t *));
    if (!s_media_db_ctx.admission || !s_media_db_ctx.requests)
        goto fail;
    if (xTaskCreate(media_db_worker, "media_db", 16384, NULL, 3, &s_media_db_ctx.owner) != pdPASS)
        goto fail;
    return true;
fail:
    if (s_media_db_ctx.requests)
        vQueueDelete(s_media_db_ctx.requests);
    if (s_media_db_ctx.admission)
        vSemaphoreDelete(s_media_db_ctx.admission);
    memset(&s_media_db_ctx, 0, sizeof(s_media_db_ctx));
    return false;
}
static int dispatch(media_db_request_t *request) {
    request->done = xSemaphoreCreateBinary();
    if (!request->done)
        return SQLITE_NOMEM;
    xSemaphoreTake(s_media_db_ctx.admission, portMAX_DELAY);
    if (s_media_db_ctx.suspended && !request->close) {
        xSemaphoreGive(s_media_db_ctx.admission);
        vSemaphoreDelete(request->done);
        return SQLITE_BUSY;
    }
    if (request->close)
        s_media_db_ctx.suspended = true;
    media_db_request_t *pointer = request;
    bool queued = xQueueSend(s_media_db_ctx.requests, &pointer, pdMS_TO_TICKS(100)) == pdTRUE;
    xSemaphoreGive(s_media_db_ctx.admission);
    if (queued)
        xSemaphoreTake(request->done, portMAX_DELAY);
    vSemaphoreDelete(request->done);
    return queued ? request->result : SQLITE_BUSY;
}
int media_db_run(media_db_operation_t operation, void *argument) {
    if (!operation || !media_db_init())
        return SQLITE_NOMEM;
    media_db_request_t request = {.operation = operation, .argument = argument};
    return dispatch(&request);
}
bool media_db_suspend(void) {
    if (!s_media_db_ctx.requests) {
        s_media_db_ctx.suspended = true;
        return true;
    }
    media_db_request_t request = {.close = true};
    return dispatch(&request) == SQLITE_OK;
}
void media_db_resume(void) {
    if (s_media_db_ctx.admission)
        xSemaphoreTake(s_media_db_ctx.admission, portMAX_DELAY);
    s_media_db_ctx.suspended = false;
    if (s_media_db_ctx.admission)
        xSemaphoreGive(s_media_db_ctx.admission);
}
#else
bool media_db_init(void) { return true; }
int media_db_run(media_db_operation_t operation, void *argument) {
    if (s_media_db_ctx.suspended)
        return SQLITE_BUSY;
    int rc = db_open();
    return rc == SQLITE_OK ? operation(s_media_db_ctx.database, argument) : rc;
}
bool media_db_suspend(void) {
    s_media_db_ctx.suspended = true;
    return db_close() == SQLITE_OK;
}
void media_db_resume(void) { s_media_db_ctx.suspended = false; }
#endif
