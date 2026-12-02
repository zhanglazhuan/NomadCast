/** Download task journal: RAM is authoritative while running; two checksummed
 * JSON slots preserve the last acknowledged checkpoint across interrupted writes.
 * A durable tombstone precedes removing a task from RAM. No TTL deletes history. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <limits.h>
#include <inttypes.h>
#include <errno.h>
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>
#include "task_store.h"
#include "app.h"
#include "esp_log.h"
#include "cJSON.h"

#define RECORD_MAX_BYTES 8192
#define CAPACITY_STEP 32
static const char *TAG = "task_store";
typedef struct { DownloadTask task; uint32_t sequence; bool deleted; } task_record_t;

static bool ensure_dir(void)
{
    char path[512];
    snprintf(path, sizeof(path), "%s", TASK_STORE_DIR);
    for (char *p = path + 1; ; ++p) {
        if (*p != '/' && *p != '\0') continue;
        char saved = *p; *p = '\0';
        if (mkdir(path, 0755) != 0 && errno != EEXIST) return false;
        *p = saved;
        if (!saved) break;
    }
    return true;
}

static uint32_t checksum(const char *text)
{
    uint32_t crc = UINT32_MAX;
    while (*text) {
        crc ^= (unsigned char)*text++;
        for (int i = 0; i < 8; ++i) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static int get_int(cJSON *obj, const char *key)
{
    cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsNumber(v)) return v->valueint;
    return cJSON_IsString(v) ? atoi(v->valuestring) : 0; /* legacy quoted numbers */
}

static void get_string(cJSON *obj, const char *key, char *dst, size_t size)
{
    cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    snprintf(dst, size, "%s", cJSON_IsString(v) ? v->valuestring : "");
}

static cJSON *record_json(const task_record_t *r)
{
    const DownloadTask *t = &r->task;
    cJSON *j = cJSON_CreateObject();
    if (!j) return NULL;
    /* Check each addition: OOM must not publish an incomplete valid record. */
#define NUM(k, v) do { if (!cJSON_AddNumberToObject(j, k, (double)(v))) goto fail; } while (0)
#define STR(k, v) do { if (!cJSON_AddStringToObject(j, k, v)) goto fail; } while (0)
    NUM("id", t->id); NUM("st", t->status); NUM("prog", t->progress);
    NUM("dur", t->duration_sec); NUM("ts", t->created_at);
    NUM("epid", t->episode_id); NUM("chid", t->channel_id); NUM("colid", t->collection_id);
    STR("ep", t->episode_title); STR("ch", t->channel_title);
    STR("path", t->file_path); STR("url", t->audio_url); STR("pub", t->pub_date);
    NUM("seq", r->sequence);
    if (!cJSON_AddBoolToObject(j, "deleted", r->deleted)) goto fail;
    return j;
fail:
    cJSON_Delete(j);
    return NULL;
#undef NUM
#undef STR
}

/* Legacy unwrapped records remain readable; all new checkpoints require CRC. */
static bool read_record(const char *path, task_record_t *out)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char *text = malloc(RECORD_MAX_BYTES + 1);
    if (!text) { fclose(f); return false; }
    size_t len = fread(text, 1, RECORD_MAX_BYTES, f);
    bool ok = !ferror(f) && feof(f);
    fclose(f);
    text[len] = '\0';
    cJSON *root = ok ? cJSON_Parse(text) : NULL;
    free(text);
    if (!root) return false;
    cJSON *j = cJSON_GetObjectItemCaseSensitive(root, "task");
    if (j) {
        cJSON *crc = cJSON_GetObjectItemCaseSensitive(root, "crc");
        char *canonical = cJSON_PrintUnformatted(j);
        ok = canonical && cJSON_IsNumber(crc) && crc->valuedouble >= 0 &&
             crc->valuedouble <= UINT32_MAX && (uint32_t)crc->valuedouble == checksum(canonical);
        free(canonical);
    } else {
        j = root;
        ok = cJSON_GetObjectItemCaseSensitive(j, "seq") == NULL;
    }
    memset(out, 0, sizeof(*out));
    DownloadTask *t = &out->task;
    if (ok) {
        t->id = get_int(j, "id"); t->status = get_int(j, "st");
        t->progress = get_int(j, "prog"); t->duration_sec = get_int(j, "dur");
        cJSON *ts = cJSON_GetObjectItemCaseSensitive(j, "ts");
        t->created_at = cJSON_IsNumber(ts) ? (time_t)ts->valuedouble : 0;
        t->episode_id = get_int(j, "epid"); t->channel_id = get_int(j, "chid");
        t->collection_id = get_int(j, "colid");
        get_string(j, "ep", t->episode_title, sizeof(t->episode_title));
        get_string(j, "ch", t->channel_title, sizeof(t->channel_title));
        get_string(j, "path", t->file_path, sizeof(t->file_path));
        get_string(j, "url", t->audio_url, sizeof(t->audio_url));
        get_string(j, "pub", t->pub_date, sizeof(t->pub_date));
        cJSON *seq = cJSON_GetObjectItemCaseSensitive(j, "seq");
        out->sequence = cJSON_IsNumber(seq) && seq->valuedouble > 0 &&
                        seq->valuedouble <= UINT32_MAX ? (uint32_t)seq->valuedouble : 0;
        out->deleted = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "deleted"));
        ok = t->id > 0 && t->status >= DOWNLOAD_STATUS_PENDING && t->status <= DOWNLOAD_STATUS_FAILED;
    }
    cJSON_Delete(root);
    return ok;
}

static void slot_path(int id, bool backup, char *path, size_t size)
{
    snprintf(path, size, "%s/%08d.json%s", TASK_STORE_DIR, id, backup ? ".bak" : "");
}

static bool latest_record(int id, task_record_t *out, bool *backup)
{
    char path[512];
    slot_path(id, false, path, sizeof(path));
    bool primary_ok = read_record(path, out) && out->task.id == id;
    uint32_t sequence = primary_ok ? out->sequence : 0;
    /* Reuse the output for the second slot. Re-read primary only when it wins,
     * avoiding another 2 KB record on the caller's bounded task stack. */
    slot_path(id, true, path, sizeof(path));
    bool backup_ok = read_record(path, out) && out->task.id == id;
    *backup = backup_ok && (!primary_ok || out->sequence > sequence);
    if (*backup) return true;
    if (!primary_ok) return false;
    slot_path(id, false, path, sizeof(path));
    return read_record(path, out) && out->task.id == id;
}

static bool write_task_file(const DownloadTask *task, bool deleted)
{
    /* This scratch record is bounded and transaction-local; nested snapshots
     * must not exhaust the 8 KB LVGL owner stack during task creation. */
    task_record_t *record = malloc(sizeof(*record));
    if (!record) return false;
    bool backup = false;
    bool existing = latest_record(task->id, record, &backup);
    if (existing && record->sequence == UINT32_MAX) { free(record); return false; }
    record->sequence = existing ? record->sequence + 1 : 1;
    record->task = *task;
    record->deleted = deleted;
    cJSON *j = record_json(record);
    free(record);
    char *body = j ? cJSON_PrintUnformatted(j) : NULL;
    cJSON_Delete(j);
    if (!body) return false;
    if (strlen(body) + 64 > RECORD_MAX_BYTES) { free(body); return false; }
    char path[512];
    slot_path(task->id, existing && !backup, path, sizeof(path));
    FILE *f = fopen(path, "wb");
    bool ok = false;
    if (f) {
        ok = fprintf(f, "{\"crc\":%" PRIu32 ",\"task\":%s}\n", checksum(body), body) > 0 && !ferror(f);
        if (fflush(f) != 0 || fsync(fileno(f)) != 0) ok = false;
        if (fclose(f) != 0) ok = false;
    }
    free(body);
    if (!ok) ESP_LOGE(TAG, "checkpoint failed for task %d; previous slot retained", task->id);
    return ok;
}

static bool store_lock(PodcastModel *m)
{
    return xSemaphoreTake(m->task_store_mutex, pdMS_TO_TICKS(1000)) == pdTRUE;
}
static void store_unlock(PodcastModel *m) { xSemaphoreGive(m->task_store_mutex); }
static int find_task(PodcastModel *m, int id)
{
    for (int i = 0; i < m->download_task_count; ++i) if (m->download_tasks[i].id == id) return i;
    return -1;
}

static bool reserve(PodcastModel *m, int count)
{
    if (count > TASK_STORE_MAX_TASKS) return false;
    if (count <= m->download_task_capacity) return true;
    int capacity = ((count + CAPACITY_STEP - 1) / CAPACITY_STEP) * CAPACITY_STEP;
    if (capacity > TASK_STORE_MAX_TASKS) capacity = TASK_STORE_MAX_TASKS;
    DownloadTask *tasks = realloc(m->download_tasks, (size_t)capacity * sizeof(*tasks));
    if (!tasks) return false;
    m->download_tasks = tasks;
    m->download_task_capacity = capacity;
    return true;
}

static bool filename_id(const char *name, int *id, bool *backup)
{
    char *end;
    long value = strtol(name, &end, 10);
    if (end == name || value <= 0 || value >= INT_MAX) return false;
    *backup = strcmp(end, ".json.bak") == 0;
    if (!*backup && strcmp(end, ".json") != 0) return false;
    *id = (int)value;
    return true;
}

int task_store_load(struct PodcastApp *app)
{
    if (!app || !app->model) return -1;
    PodcastModel *m = app->model;
    if (!store_lock(m)) return -1;
    if (!ensure_dir()) { store_unlock(m); return 0; } /* no card: UI may still browse online */
    DIR *d = opendir(TASK_STORE_DIR);
    if (!d) { store_unlock(m); return -1; }
    PodcastModel loaded = { .next_download_id = 1 };
    bool ok = true;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        int id; bool backup;
        if (!filename_id(de->d_name, &id, &backup)) continue;
        if (id >= loaded.next_download_id) loaded.next_download_id = id + 1;
        if (backup) {
            char primary[512]; struct stat st;
            slot_path(id, false, primary, sizeof(primary));
            if (stat(primary, &st) == 0) continue; /* primary entry processes both slots */
            if (errno != ENOENT) { ok = false; break; }
        }
        task_record_t record;
        if (!latest_record(id, &record, &backup)) {
            ESP_LOGW(TAG, "ignoring invalid task %d (ID remains reserved)", id);
            continue;
        }
        if (record.deleted) continue;
        if (!reserve(&loaded, loaded.download_task_count + 1)) { ok = false; break; }
        loaded.download_tasks[loaded.download_task_count++] = record.task;
    }
    closedir(d);
    if (ok) {
        podcast_model_download_lock(app);
        free(m->download_tasks);
        m->download_tasks = loaded.download_tasks;
        m->download_task_count = loaded.download_task_count;
        m->download_task_capacity = loaded.download_task_capacity;
        m->next_download_id = loaded.next_download_id;
        podcast_model_download_unlock(app);
    } else {
        free(loaded.download_tasks);
        ESP_LOGE(TAG, "task load exceeds memory/capacity or storage failed");
    }
    store_unlock(m);
    return ok ? m->download_task_count : -1;
}

int task_store_create(struct PodcastApp *app, const char *ep_title, const char *ch_title,
                      int duration_sec, const char *path, const char *audio_url,
                      int episode_id, int channel_id, int collection_id, const char *pub_date)
{
    /* Reject an unrepresentable destination rather than checkpointing a
     * truncated URL/path that cannot be downloaded or recovered correctly. */
    if (!path || !audio_url || strlen(path) >= sizeof(((DownloadTask *)0)->file_path) ||
        strlen(audio_url) >= sizeof(((DownloadTask *)0)->audio_url)) return -1;
    if (!app || !app->model) return -1;
    PodcastModel *m = app->model;
    if (!store_lock(m)) return -1;
    if (!ensure_dir() || m->next_download_id >= INT_MAX) { store_unlock(m); return -1; }
    podcast_model_download_lock(app);
    bool room = reserve(m, m->download_task_count + 1);
    podcast_model_download_unlock(app);
    if (!room) { store_unlock(m); return -1; }
    /* The card/host may have added records since this app loaded. Never reuse
     * a name, even if its checkpoint is corrupt or belongs to a tombstone. */
    int id = 0;
    for (int attempt = 0; attempt < TASK_STORE_MAX_TASKS * 2 + 16 && m->next_download_id < INT_MAX; ++attempt) {
        int candidate = m->next_download_id++;
        char primary[512], backup[512]; struct stat st;
        slot_path(candidate, false, primary, sizeof(primary));
        slot_path(candidate, true, backup, sizeof(backup));
        if (stat(primary, &st) == 0) continue;
        if (errno != ENOENT) break;
        if (stat(backup, &st) == 0) continue;
        if (errno != ENOENT) break;
        id = candidate; break;
    }
    if (!id) { store_unlock(m); return -1; }
    DownloadTask *t = calloc(1, sizeof(*t));
    if (!t) { store_unlock(m); return -1; }
    t->id = id; t->status = DOWNLOAD_STATUS_PENDING;
    t->created_at = time(NULL); t->duration_sec = duration_sec;
    t->episode_id = episode_id; t->channel_id = channel_id; t->collection_id = collection_id;
    snprintf(t->episode_title, sizeof(t->episode_title), "%s", ep_title ? ep_title : "");
    snprintf(t->channel_title, sizeof(t->channel_title), "%s", ch_title ? ch_title : "");
    snprintf(t->file_path, sizeof(t->file_path), "%s", path ? path : "");
    snprintf(t->audio_url, sizeof(t->audio_url), "%s", audio_url ? audio_url : "");
    snprintf(t->pub_date, sizeof(t->pub_date), "%s", pub_date ? pub_date : "");
    if (!write_task_file(t, false)) { free(t); store_unlock(m); return -1; }
    podcast_model_download_lock(app);
    m->download_tasks[m->download_task_count++] = *t;
    podcast_model_download_unlock(app);
    free(t);
    store_unlock(m);
    return id;
}

bool task_store_update(struct PodcastApp *app, int id)
{
    if (!app || !app->model) return false;
    PodcastModel *m = app->model;
    podcast_model_download_lock(app);
    int idx = find_task(m, id);
    if (idx >= 0) m->download_tasks[idx].persist_dirty = true;
    podcast_model_download_unlock(app);
    if (idx < 0 || !store_lock(m)) return false;
    DownloadTask snapshot;
    podcast_model_download_lock(app);
    idx = find_task(m, id);
    if (idx >= 0) snapshot = m->download_tasks[idx];
    podcast_model_download_unlock(app);
    bool ok = idx >= 0 && write_task_file(&snapshot, false);
    if (ok) {
        podcast_model_download_lock(app);
        idx = find_task(m, id);
        if (idx >= 0 && m->download_tasks[idx].status == snapshot.status &&
            m->download_tasks[idx].progress == snapshot.progress &&
            m->download_tasks[idx].duration_sec == snapshot.duration_sec)
            m->download_tasks[idx].persist_dirty = false;
        podcast_model_download_unlock(app);
    }
    store_unlock(m);
    return ok;
}

bool task_store_delete(struct PodcastApp *app, int id)
{
    if (!app || !app->model) return false;
    PodcastModel *m = app->model;
    if (!store_lock(m)) return false;
    DownloadTask snapshot;
    podcast_model_download_lock(app);
    int idx = find_task(m, id);
    if (idx >= 0) snapshot = m->download_tasks[idx];
    podcast_model_download_unlock(app);
    bool ok = idx >= 0 && write_task_file(&snapshot, true);
    if (ok) {
        podcast_model_download_lock(app);
        idx = find_task(m, id);
        if (idx >= 0) {
            memmove(&m->download_tasks[idx], &m->download_tasks[idx + 1],
                    (m->download_task_count - idx - 1) * sizeof(snapshot));
            --m->download_task_count;
        }
        podcast_model_download_unlock(app);
    }
    store_unlock(m);
    return ok;
}

void task_store_retry_dirty(struct PodcastApp *app)
{
    int ids[4], count = 0;
    podcast_model_download_lock(app);
    for (int i = 0; i < app->model->download_task_count && count < 4; ++i)
        if (app->model->download_tasks[i].persist_dirty) ids[count++] = app->model->download_tasks[i].id;
    podcast_model_download_unlock(app);
    for (int i = 0; i < count; ++i) (void)task_store_update(app, ids[i]);
}
