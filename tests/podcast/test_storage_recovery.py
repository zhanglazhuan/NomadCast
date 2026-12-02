"""Compile production persistence/remux code with host filesystem fault injection.
Run: python tests/podcast/test_storage_recovery.py (gcc and local ESP-IDF cJSON).
"""
from pathlib import Path
import os
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
IDF = Path(os.environ.get("IDF_PATH", "C:/Espressif/frameworks/esp-idf-v5.5.3"))
CJSON = IDF / "components/json/cJSON"
CC = shutil.which("gcc")
if not CC or not (CJSON / "cJSON.c").exists():
    raise SystemExit("gcc and ESP-IDF cJSON sources are required (set IDF_PATH)")

SHIM = r"""
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#define mkdir(path, mode) _mkdir(path)
#define fsync _commit
#endif
"""
with tempfile.TemporaryDirectory(prefix="nomadcast-storage-") as directory:
    work = Path(directory)
    (work / "host.h").write_text(SHIM)
    (work / "esp_log.h").write_text("#define ESP_LOGE(tag, ...) ((void)(tag))\n#define ESP_LOGW(tag, ...) ((void)(tag))\n#define ESP_LOGI(tag, ...) ((void)(tag))\n")
    model = (ROOT / "apps/podcast/model.h").read_text(encoding="utf-8")
    status = re.search(r"typedef enum \{\s*DOWNLOAD_STATUS_PENDING.*?\} download_status_t;", model, re.S).group()
    task = re.search(r"typedef struct \{\s*int\s+id;\s*int\s+episode_id;.*?\} DownloadTask;", model, re.S).group()
    (work / "model.h").write_text("#pragma once\n#include \"host.h\"\n" + status + "\n" + task + r"""
typedef void *SemaphoreHandle_t;
typedef struct PodcastModel {
    DownloadTask *download_tasks;
    int download_task_count, download_task_capacity, next_download_id;
    SemaphoreHandle_t download_mutex, task_store_mutex;
} PodcastModel;
struct PodcastApp;
void podcast_model_download_lock(struct PodcastApp *app);
void podcast_model_download_unlock(struct PodcastApp *app);
#define pdMS_TO_TICKS(ms) (ms)
#define pdTRUE 1
static inline int xSemaphoreTake(void *m, unsigned ticks) { (void)m; (void)ticks; return 1; }
static inline void xSemaphoreGive(void *m) { (void)m; }
""")
    (work / "app.h").write_text('#pragma once\n#include "model.h"\ntypedef struct PodcastApp { PodcastModel *model; } PodcastApp;\n')
    for filename in ("task_store.c", "task_store.h", "mp4_remux.c", "mp4_remux.h"):
        shutil.copyfile(ROOT / "apps/podcast" / filename, work / filename)
    (work / "task_test.c").write_text(r"""
#include "host.h"
#include <assert.h>
#include "app.h"
static bool model_locked, fail_writes;
void podcast_model_download_lock(struct PodcastApp *app) { (void)app; assert(!model_locked); model_locked = true; }
void podcast_model_download_unlock(struct PodcastApp *app) { (void)app; assert(model_locked); model_locked = false; }
static FILE *checked_open(const char *path, const char *mode) {
    assert(!model_locked); /* Disk I/O must never hold the download/model mutex. */
    if (fail_writes && strchr(mode, 'w')) { errno = EIO; return NULL; }
    return fopen(path, mode);
}
#define fopen checked_open
#include "task_store.c"
#undef fopen
static void reload(PodcastApp *app) { assert(task_store_load(app) >= 0); }
int main(void) {
    PodcastModel model = { .next_download_id = 1 };
    PodcastApp app = { .model = &model };
    assert(task_store_load(&app) == 0);
    char long_url[1025]; memset(long_url, 'x', sizeof(long_url)-1); long_url[sizeof(long_url)-1] = 0;
    assert(task_store_create(&app, "bad", "ch", 1, "path", long_url, 0, 0, 0, "") < 0);
    assert(model.download_task_count == 0 && model.next_download_id == 1);
    int id = task_store_create(&app, "title\n\"quoted\"", "channel", 60, "/audio", "https://audio", 3, 4, 5, "today");
    assert(id == 1 && model.download_task_count == 1);
    reload(&app);
    assert(!strcmp(model.download_tasks[0].episode_title, "title\n\"quoted\""));
    model.download_tasks[0].status = DOWNLOAD_STATUS_DOWNLOADING;
    assert(task_store_update(&app, id));
    // Simulate a power cut during the newest slot write: older valid state survives.
    char path[512]; slot_path(id, true, path, sizeof(path));
    FILE *f = fopen(path, "wb"); assert(f); fputs("{\"crc\":123,", f); fclose(f);
    reload(&app);
    assert(model.download_tasks[0].status == DOWNLOAD_STATUS_PENDING);
    // A failed checkpoint is observable, stays dirty, and preserves its predecessor.
    model.download_tasks[0].status = DOWNLOAD_STATUS_COMPLETED;
    fail_writes = true;
    assert(!task_store_update(&app, id) && model.download_tasks[0].persist_dirty);
    assert(!task_store_delete(&app, id) && model.download_task_count == 1);
    fail_writes = false;
    task_store_retry_dirty(&app);
    assert(!model.download_tasks[0].persist_dirty);
    reload(&app);
    assert(model.download_tasks[0].status == DOWNLOAD_STATUS_COMPLETED);
    assert(task_store_delete(&app, id));
    reload(&app); assert(model.download_task_count == 0);
    // Deleted/torn records reserve IDs; obsolete .next_id cannot cause overwrites.
    f = fopen(TASK_STORE_DIR "/.next_id", "wb"); assert(f); fputs("1", f); fclose(f);
    int next = task_store_create(&app, "second", "channel", 10, "/second", "url", 6, 4, 5, "");
    assert(next == 2);
    slot_path(99, false, path, sizeof(path)); f = fopen(path, "wb"); assert(f); fputs("{bad", f); fclose(f);
    reload(&app); assert(model.next_download_id == 100);
    for (int i = model.download_task_count; i < TASK_STORE_MAX_TASKS; ++i)
        assert(task_store_create(&app, "bounded", "ch", 1, "path", "url", i, 0, 0, "") > 0);
    assert(task_store_create(&app, "overflow", "ch", 1, "path", "url", 0, 0, 0, "") < 0);
    assert(model.download_task_count == TASK_STORE_MAX_TASKS);
    // Checksum detects a valid-JSON bit change and falls back to the other slot.
    model.download_tasks[0].status = DOWNLOAD_STATUS_FAILED;
    assert(task_store_update(&app, next));
    task_record_t current; bool backup; assert(latest_record(next, &current, &backup));
    slot_path(next, backup, path, sizeof(path));
    f = fopen(path, "r+b"); assert(f); char data[8192]; size_t n = fread(data, 1, sizeof(data)-1, f); data[n] = 0;
    char *field = strstr(data, "\"st\":3"); assert(field); field[5] = '0';
    rewind(f); assert(fwrite(data, 1, n, f) == n); fclose(f);
    reload(&app); assert(model.download_tasks[0].status == DOWNLOAD_STATUS_PENDING);
    free(model.download_tasks);
    puts("Task recovery passed: torn/corrupt slots, CRC, dirty retry, tombstones, IDs, capacity, short model locks");
    return 0;
}
""")
    (work / "audio_test.c").write_text(r"""
#include "host.h"
#include <assert.h>
#include "mp4_remux.c"
static int calls;
static bool cancel(void *ctx) { (void)ctx; return ++calls < 2; }
int main(void) {
    FILE *f = fopen("source.aac", "wb"); assert(f);
    unsigned char header[7], payload[100] = {0};
    adts_header(header, 1, 4, 2, 107);
    for (int i = 0; i < 100; ++i) { fwrite(header, 1, 7, f); fwrite(payload, 1, 100, f); }
    fclose(f);
    assert(aac_file_probe("source.aac", NULL));
    assert(mp4_copy_file("source.aac", "complete.aac", NULL, NULL));
    assert(audio_file_commit_status("complete.aac") == 1);
    // Cancellation leaves an explicit, synced incomplete checkpoint.
    assert(!mp4_copy_file("source.aac", "cancelled.aac", cancel, NULL));
    assert(audio_file_commit_status("cancelled.aac") == -1);
    // A nonempty valid ADTS prefix is not a completed download.
    assert(aac_file_probe("cancelled.aac", NULL) == false || audio_file_commit_status("cancelled.aac") < 0);
    f = fopen("complete.aac", "wb"); fwrite(header, 1, 7, f); fclose(f);
    assert(audio_file_commit_status("complete.aac") == -1);
    f = fopen("complete.aac.commit", "wb"); fputs("NC-AU", f); fclose(f);
    assert(audio_file_commit_status("complete.aac") == -1);
    assert(audio_file_commit_status("source.aac") == 0); // legacy file
    puts("Audio recovery passed: committed length, cancellation, truncated data/checkpoint, legacy files");
    return 0;
}
""")
    for name in ("task", "audio"):
        executable = work / (name + (".exe" if os.name == "nt" else ""))
        args = [CC, "-std=c11", "-Wall", "-Wextra", "-Werror", "-include", str(work / "host.h"),
                "-I", str(work), "-I", str(CJSON), '-DTASK_STORE_DIR="journal"', "-DTASK_STORE_MAX_TASKS=4",
                str(work / f"{name}_test.c")]
        if name == "task": args.append(str(CJSON / "cJSON.c"))
        args += ["-o", str(executable), "-lm"]
        subprocess.run(args, check=True)
        subprocess.run([str(executable)], cwd=work, check=True)
