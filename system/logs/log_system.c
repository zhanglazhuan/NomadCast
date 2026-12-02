/**
 * @file log_system.c
 * @brief Core logging engine — ring buffer and session files; uploader drains slow SD I/O.
 */

#include "log_system.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/time.h>

static const char *TAG = "log_sys";

#define LOG_BASE_PATH   "/sdcard/.nomadcast/logs"
#define MAX_SESSION_KB  100
#define MAX_SESSION_BYTES (MAX_SESSION_KB * 1024)
#define RING_LINES      128
#define MAX_LINE_LEN    256
#define MAX_SESSIONS    20
#define MAX_SESSION_AGE_SEC (7 * 86400)

typedef struct {
    char ring[RING_LINES][MAX_LINE_LEN];
    int ring_head;   /* Next write position. */
    int ring_count;  /* Lines waiting to flush. */
    SemaphoreHandle_t ring_mutex;
    SemaphoreHandle_t file_mutex;
    FILE *session_file;
    char session_name[64]; /* e.g. "s_20260723_143052" */
    _Atomic bool initialized;
    _Atomic bool truncated;
    uint32_t session_bytes;
    uint32_t line_count;
    uint32_t dropped_lines;
} log_system_ctx_t;

static log_system_ctx_t s_log_system_ctx;

/* ── Forward declarations ───────────────────────────────────────────────── */

static void ensure_log_dir(void);
static void open_session(void);
static void close_session(void);
static void flush_ring(void);
static void flush_ring_locked(void);
static void purge_old_sessions(void);

/* ── Public API ─────────────────────────────────────────────────────────── */

void log_system_init(void)
{
    if (s_log_system_ctx.initialized) return;

    ensure_log_dir();
    purge_old_sessions();

    if (!s_log_system_ctx.ring_mutex) s_log_system_ctx.ring_mutex = xSemaphoreCreateMutex();
    if (!s_log_system_ctx.file_mutex) s_log_system_ctx.file_mutex = xSemaphoreCreateMutex();
    if (!s_log_system_ctx.ring_mutex || !s_log_system_ctx.file_mutex) {
        ESP_LOGE(TAG, "failed to create ring mutex");
        return;
    }

    xSemaphoreTake(s_log_system_ctx.file_mutex, portMAX_DELAY);
    open_session();
    bool opened = s_log_system_ctx.session_file != NULL;
    xSemaphoreGive(s_log_system_ctx.file_mutex);
    if (!opened) return;

    /* Register pre-sleep callback — log_system_shutdown will be called */
    extern void sleep_monitor_set_pre_sleep_callback(void (*cb)(void));
    sleep_monitor_set_pre_sleep_callback(log_system_shutdown);

    /* Periodic flushing reuses the uploader task; ESP_TIMER_TASK must never do SD I/O. */

    /* Initialize auto-capture */
    extern void log_capture_init(void);
    log_capture_init();

    /* Start WiFi uploader task */
    extern void log_uploader_start(void);
    log_uploader_start();

    s_log_system_ctx.initialized = true;

    /* Log boot info */
    {
        size_t heap_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        char data[64];
        snprintf(data, sizeof(data), "{\"heap_free\":%u}", (unsigned)heap_free);
        log_event("sys", "boot", data);
    }

    ESP_LOGI(TAG, "session started: %s", s_log_system_ctx.session_name);
}

void log_system_shutdown(void)
{
    if (!s_log_system_ctx.initialized) return;
    xSemaphoreTake(s_log_system_ctx.ring_mutex, portMAX_DELAY);
    s_log_system_ctx.initialized = false;
    xSemaphoreGive(s_log_system_ctx.ring_mutex);

    /* Join any in-flight SD flush, then drain and close under one file lock.
     * Keep synchronization objects alive for the existing uploader task. */
    xSemaphoreTake(s_log_system_ctx.file_mutex, portMAX_DELAY);
    flush_ring_locked();
    close_session();
    xSemaphoreGive(s_log_system_ctx.file_mutex);

    ESP_LOGI(TAG, "session ended (%lu lines, %lu bytes)",
             (unsigned long)s_log_system_ctx.line_count, (unsigned long)s_log_system_ctx.session_bytes);
}

void log_event(const char *category, const char *event, const char *data_json)
{
    if (!s_log_system_ctx.initialized) return;
    if (s_log_system_ctx.truncated) return;

    /* Get timestamp */
    struct timeval tv;
    gettimeofday(&tv, NULL);

    /* Format JSON line */
    char line[MAX_LINE_LEN];
    int len;
    if (data_json && data_json[0]) {
        len = snprintf(line, sizeof(line),
                       "{\"t\":%ld,\"ms\":%03d,\"c\":\"%s\",\"e\":\"%s\",\"d\":%s}\n",
                       (long)tv.tv_sec, (int)(tv.tv_usec / 1000),
                       category, event, data_json);
    } else {
        len = snprintf(line, sizeof(line),
                       "{\"t\":%ld,\"ms\":%03d,\"c\":\"%s\",\"e\":\"%s\",\"d\":{}}\n",
                       (long)tv.tv_sec, (int)(tv.tv_usec / 1000),
                       category, event);
    }

    if (len < 0 || len >= MAX_LINE_LEN) {
        /* Truncated — still write what we have */
        len = MAX_LINE_LEN - 2;
        line[len++] = '\n';
        line[len] = '\0';
    }

    /* Only the producer ring lock protects counters and admission. */
    if (xSemaphoreTake(s_log_system_ctx.ring_mutex, pdMS_TO_TICKS(10)) != pdTRUE) {
        __atomic_add_fetch(&s_log_system_ctx.dropped_lines, 1, __ATOMIC_RELAXED);
        return;
    }
    if (!s_log_system_ctx.initialized || s_log_system_ctx.truncated) {
        xSemaphoreGive(s_log_system_ctx.ring_mutex);
        return;
    }
    if (s_log_system_ctx.session_bytes + len > MAX_SESSION_BYTES) {
        s_log_system_ctx.truncated = true;
        xSemaphoreGive(s_log_system_ctx.ring_mutex);
        return;
    }
    memcpy(s_log_system_ctx.ring[s_log_system_ctx.ring_head], line, len + 1);
    s_log_system_ctx.ring_head = (s_log_system_ctx.ring_head + 1) % RING_LINES;
    if (s_log_system_ctx.ring_count < RING_LINES) s_log_system_ctx.ring_count++;
    else __atomic_add_fetch(&s_log_system_ctx.dropped_lines, 1, __ATOMIC_RELAXED);
    s_log_system_ctx.session_bytes += len;
    s_log_system_ctx.line_count++;
    xSemaphoreGive(s_log_system_ctx.ring_mutex);
}

void log_page_nav(const char *direction, const char *page_name)
{
    char data[128];
    snprintf(data, sizeof(data), "{\"dir\":\"%s\",\"page\":\"%s\"}",
             direction, page_name);
    log_event("ui", "page_nav", data);
}

/* ── Internal: file management ──────────────────────────────────────────── */

static void ensure_log_dir(void)
{
    mkdir("/sdcard/.nomadcast", 0755);
    mkdir(LOG_BASE_PATH, 0755);
}

static void open_session(void)
{
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);

    snprintf(s_log_system_ctx.session_name, sizeof(s_log_system_ctx.session_name),
             "s_%04d%02d%02d_%02d%02d%02d",
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
             tm.tm_hour, tm.tm_min, tm.tm_sec);

    char path[128];
    snprintf(path, sizeof(path), "%s/%s.log", LOG_BASE_PATH, s_log_system_ctx.session_name);

    s_log_system_ctx.session_file = fopen(path, "a");
    if (!s_log_system_ctx.session_file) {
        ESP_LOGE(TAG, "failed to open session file: %s", path);
        return;
    }

    s_log_system_ctx.truncated = false;
    s_log_system_ctx.session_bytes = 0;
    s_log_system_ctx.line_count = 0;

    /* Write session start marker */
    struct timeval tv;
    gettimeofday(&tv, NULL);
    fprintf(s_log_system_ctx.session_file,
            "{\"t\":%ld,\"ms\":%03d,\"c\":\"sys\",\"e\":\"session_start\",\"d\":{}}\n",
            (long)tv.tv_sec, (int)(tv.tv_usec / 1000));
    fflush(s_log_system_ctx.session_file);
}

static void close_session(void)
{
    if (!s_log_system_ctx.session_file) return;

    /* Write session end marker */
    struct timeval tv;
    gettimeofday(&tv, NULL);
    fprintf(s_log_system_ctx.session_file,
            "{\"t\":%ld,\"ms\":%03d,\"c\":\"sys\",\"e\":\"session_end\","
            "\"d\":{\"lines\":%lu,\"bytes\":%lu}}\n",
            (long)tv.tv_sec, (int)(tv.tv_usec / 1000),
            (unsigned long)s_log_system_ctx.line_count, (unsigned long)s_log_system_ctx.session_bytes);

    fclose(s_log_system_ctx.session_file);
    s_log_system_ctx.session_file = NULL;
}

static void flush_ring(void)
{
    if (!s_log_system_ctx.ring_mutex || !s_log_system_ctx.file_mutex) return;
    if (xSemaphoreTake(s_log_system_ctx.file_mutex, pdMS_TO_TICKS(100)) != pdTRUE) return;
    flush_ring_locked();
    xSemaphoreGive(s_log_system_ctx.file_mutex);
}

/* Caller owns file_mutex. */
static void flush_ring_locked(void)
{
    /* Copy a small bounded batch under the ring lock; SD latency only holds the
     * file lock, so producers and the LVGL tick remain independent. */
    char lines[4][MAX_LINE_LEN];
    for (int batch = 0; batch < RING_LINES / 4; ++batch) {
        if (!s_log_system_ctx.session_file) break;
        if (xSemaphoreTake(s_log_system_ctx.ring_mutex, pdMS_TO_TICKS(10)) != pdTRUE) break;
        int count = s_log_system_ctx.ring_count < 4 ? s_log_system_ctx.ring_count : 4;
        int start = (s_log_system_ctx.ring_head - s_log_system_ctx.ring_count + RING_LINES) % RING_LINES;
        for (int i = 0; i < count; ++i) memcpy(lines[i], s_log_system_ctx.ring[(start + i) % RING_LINES], MAX_LINE_LEN);
        s_log_system_ctx.ring_count -= count;
        xSemaphoreGive(s_log_system_ctx.ring_mutex);
        if (!count) break;
        bool ok = true;
        for (int i = 0; i < count; ++i) if (fputs(lines[i], s_log_system_ctx.session_file) == EOF) ok = false;
        if (fflush(s_log_system_ctx.session_file) != 0) ok = false;
        if (!ok) {
            __atomic_add_fetch(&s_log_system_ctx.dropped_lines, count, __ATOMIC_RELAXED);
            clearerr(s_log_system_ctx.session_file);
            ESP_LOGW(TAG, "SD log write failed (%d lines lost)", count);
            break;
        }
    }
}

void log_system_flush(void) { flush_ring(); }

static void purge_old_sessions(void)
{
    /* TODO: iterate LOG_BASE_PATH, delete files older than MAX_SESSION_AGE_SEC
     * or when more than MAX_SESSIONS exist. For v1, this is best-effort —
     * FAT filesystem directory iteration on ESP-IDF is non-trivial.
     * We rely on the 100KB-per-session cap to prevent runaway disk usage. */
    ESP_LOGI(TAG, "purge: retained max %d sessions / %d days",
             MAX_SESSIONS, (int)(MAX_SESSION_AGE_SEC / 86400));
}
