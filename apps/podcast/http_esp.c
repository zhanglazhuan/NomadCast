/**
 * @file http_esp.c
 * @brief ESP-IDF HTTP sync client — esp_http_client wrapper.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "hal.h"
#include "lang.h"
#include "server_config.h"
#include "flash_store.h"

static const char *TAG = "http_esp";

static char g_http_last_error[128];

const char *http_last_error(void) { return g_http_last_error; }

/* Only attach the auth headers to requests that target our own aggregation
 * server; direct CDN downloads must not leak the key or device identity to
 * third parties. */
static bool url_is_our_server(const char *url)
{
    return strncmp(url, NOMADCAST_SERVER_BASE, strlen(NOMADCAST_SERVER_BASE)) == 0;
}

static void http_set_server_headers(esp_http_client_handle_t client, const char *url)
{
    if (!url_is_our_server(url))
        return;

    esp_http_client_set_header(client, "X-Api-Key", NOMADCAST_API_KEY);

    char devid[24] = {0};
    if (flash_get_device_id(devid, sizeof(devid)) > 0)
        esp_http_client_set_header(client, "X-Device-Id", devid);
}

/* Xiaoyuzhou's track URL embeds the final CDN path.  Some ESP-TLS/server
 * combinations expose a 302 response but not its Location header, so derive
 * the equivalent CDN URL as a bounded fallback. */
static bool derive_xiaoyuzhou_cdn_url(const char *url, char *out, size_t out_sz)
{
    const char *marker = strstr(url, "media.xyzcdn.net/");
    if (!marker) return false;
    int n = snprintf(out, out_sz, "https://%s", marker);
    return n > 0 && (size_t)n < out_sz;
}

#define HTTP_MAX_BODY (1024 * 1024)
static _Atomic bool s_cancelled;
void http_client_init(void) { s_cancelled = false; }
void http_client_deinit(void) { s_cancelled = true; }
void http_client_cancel_pending(void) { s_cancelled = true; }

static char *read_response(esp_http_client_handle_t client, int content_len, int *out_len)
{
    if (out_len) *out_len = 0;
    if (content_len > HTTP_MAX_BODY || s_cancelled) return NULL;
    int capacity = content_len > 0 ? content_len + 1 : 16384;
    if (capacity < 2) capacity = 2;
    char *body = heap_caps_malloc(capacity, MALLOC_CAP_SPIRAM);
    if (!body) return NULL;
    int total = 0;
    int64_t deadline = esp_timer_get_time() + 45000000;
    bool complete = false;
    while (!s_cancelled && esp_timer_get_time() < deadline) {
        if (total == capacity - 1) {
            if (esp_http_client_is_complete_data_received(client)) { complete = true; break; }
            if (capacity >= HTTP_MAX_BODY + 1) break;
            int next = capacity * 2;
            if (next > HTTP_MAX_BODY + 1) next = HTTP_MAX_BODY + 1;
            char *grown = heap_caps_realloc(body, next, MALLOC_CAP_SPIRAM);
            if (!grown) break;
            body = grown; capacity = next;
        }
        int n = esp_http_client_read(client, body + total, capacity - total - 1);
        if (n < 0) break;
        total += n;
        if (esp_http_client_is_complete_data_received(client)) { complete = true; break; }
        if (n == 0) break;
    }
    if (!complete || s_cancelled) {
        free(body);
        snprintf(g_http_last_error, sizeof(g_http_last_error), "Response incomplete, cancelled or exceeds %d bytes", HTTP_MAX_BODY);
        return NULL;
    }
    body[total] = '\0';
    if (out_len) *out_len = total;
    return body;
}

char *http_get_sync(const char *url, int *out_status, int *out_len)
{
    return http_get_sync_timeout(url, out_status, out_len, 15000);
}

char *http_get_sync_timeout(const char *url, int *out_status, int *out_len, int timeout_ms)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = timeout_ms,
        .buffer_size = 4096,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .max_redirection_count = 10,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        snprintf(g_http_last_error, sizeof(g_http_last_error), "%s", tr(STR_HTTP_INIT_FAILED));
        ESP_LOGE(TAG, "%s", g_http_last_error);
        if (out_status) *out_status = 0;
        if (out_len)    *out_len = 0;
        return NULL;
    }

    http_set_server_headers(client, url);

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        snprintf(g_http_last_error, sizeof(g_http_last_error), tr(STR_CONNECT_FAILED), esp_err_to_name(err));
        ESP_LOGE(TAG, "Open failed: %s", esp_err_to_name(err));
        if (out_status) *out_status = 0;
        if (out_len)    *out_len = 0;
        esp_http_client_cleanup(client);
        return NULL;
    }

    int content_len = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    ESP_LOGI(TAG, "%s → HTTP %d, len=%d", url, status, content_len);

    if (out_status) *out_status = status;

    if (status != 200) {
        snprintf(g_http_last_error, sizeof(g_http_last_error), "HTTP %d", status);
        ESP_LOGW(TAG, "HTTP status %d, body may be empty", status);
        if (content_len <= 0) {
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            if (out_len) *out_len = 0;
            return NULL;
        }
    }

    char *body = read_response(client, content_len, out_len);

    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (body) g_http_last_error[0] = '\0';
    ESP_LOGI(TAG, "Response %s", body ? "complete" : "rejected");
    return body;
}

char *http_post_json_sync(const char *url, const char *json_body,
                          int *out_status, int *out_len)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 10000,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        if (out_status) *out_status = 0;
        if (out_len)    *out_len = 0;
        return NULL;
    }

    http_set_server_headers(client, url);

    esp_http_client_set_method(client, HTTP_METHOD_POST);
    esp_http_client_set_header(client, "Content-Type", "application/json");

    int body_len = (int)strlen(json_body);
    esp_http_client_set_post_field(client, json_body, body_len);

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "POST open failed: %s", esp_err_to_name(err));
        if (out_status) *out_status = 0;
        if (out_len)    *out_len = 0;
        esp_http_client_cleanup(client);
        return NULL;
    }

    int content_len = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (out_status) *out_status = status;

    char *body = read_response(client, content_len, out_len);

    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    return body;
}

void http_free_response_body(void *body)
{
    free(body);
}

/* ── Streaming download to file (for audio downloads) ──────────────────── */

#include <sys/stat.h>

bool http_download_to_file(const char *url, const char *file_path,
                           http_dl_progress_cb progress_cb)
{
    /* Ensure parent directory exists */
    char dir[512];
    snprintf(dir, sizeof(dir), "%s", file_path);
    char *slash = strrchr(dir, '/');
    if (slash) { *slash = '\0'; }
    {
        char tmp[512]; snprintf(tmp, sizeof(tmp), "%s", dir);
        for (char *p = tmp + 1; *p; p++) {
            if (*p == '/') { *p = '\0'; mkdir(tmp, 0755); *p = '/'; }
        }
        mkdir(tmp, 0755);
    }

    /* Let esp_http_client follow CDN redirects.  In particular, the
     * xiaoyuzhou endpoint can return a redirect to a signed CDN URL and can
     * legitimately use more than one hop.  Manual Location handling was
     * prone to treating a repeated/normalized Location as a redirect loop. */
    char current_url[1024];
    snprintf(current_url, sizeof(current_url), "%s", url);

    for (int redirect = 0; redirect < 10; redirect++) {
        esp_http_client_config_t cfg = {
            .url = current_url,
            /* 15 s transport timeout, not 120 s: on app exit the worker must
             * notice within ~15 s and unwind, otherwise the UI thread blocks in
             * podcast_controller_deinit()'s wait loop. A continuously flowing
             * download is unaffected — this only fires when the connection is
             * fully stalled (no data for 15 s). */
            .timeout_ms = 15000,
            .buffer_size = 16384,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .max_redirection_count = 0,
            .disable_auto_redirect = true,
        };
        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (!client) {
            ESP_LOGE(TAG, "dl: failed to init client");
            return false;
        }

        /* Some CDN edges reset the TLS session when they see the tiny
         * ESP-IDF default user-agent/keep-alive pattern.  Use ordinary media
         * download headers and request a cleanly terminated response. */
        esp_http_client_set_header(client, "User-Agent", "Mozilla/5.0");
        esp_http_client_set_header(client, "Accept", "audio/mp4,audio/*,*/*;q=0.8");
        esp_http_client_set_header(client, "Connection", "close");
        http_set_server_headers(client, current_url);

        struct stat existing_st;
        long resume_offset = (stat(file_path, &existing_st) == 0 &&
                              existing_st.st_size > 0) ? (long)existing_st.st_size : 0;
        if (resume_offset > 0) {
            char range[64];
            snprintf(range, sizeof(range), "bytes=%ld-", resume_offset);
            esp_http_client_set_header(client, "Range", range);
            ESP_LOGI(TAG, "dl: resuming at byte %ld", resume_offset);
        }

        esp_err_t err = esp_http_client_open(client, 0);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "dl: open failed: %s", esp_err_to_name(err));
            esp_http_client_cleanup(client);
            return false;
        }

        int content_len = esp_http_client_fetch_headers(client);
        int status = esp_http_client_get_status_code(client);

        if (status == 301 || status == 302 || status == 307 || status == 308) {
            /* A redirect can remain only when the client exhausted its
             * built-in limit.  Preserve the old fallback for unusual CDN
             * responses, but do not spin on the same Location forever. */
            char *loc = NULL;
            esp_http_client_get_header(client, "Location", &loc);
            char next_url[1024];
            bool have_next = loc && loc[0] && strcmp(loc, current_url) != 0;
            if (have_next) {
                snprintf(next_url, sizeof(next_url), "%s", loc);
            } else if (derive_xiaoyuzhou_cdn_url(current_url, next_url, sizeof(next_url)) &&
                       strcmp(next_url, current_url) != 0) {
                ESP_LOGW(TAG, "dl: 302 Location unavailable; derived CDN URL");
                have_next = true;
            }
            if (!have_next) {
                ESP_LOGE(TAG, "dl: redirect loop or missing Location (%s)", current_url);
                esp_http_client_close(client);
                esp_http_client_cleanup(client);
                return false;
            }
            snprintf(current_url, sizeof(current_url), "%s", next_url);
            ESP_LOGI(TAG, "dl: redirect %d → %s", status, current_url);
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            continue;
        }

        if (status == 416) {
            /* Range Not Satisfiable: the resume offset is at/after EOF, so the
             * local file already covers the whole remote file (or it shrank).
             * Restart from byte 0 rather than failing the task. */
            ESP_LOGW(TAG, "dl: HTTP 416 (range past EOF) — restarting from byte 0");
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            unlink(file_path);
            snprintf(current_url, sizeof(current_url), "%s", url);
            redirect = -1;   /* loop ++ makes it 0 → re-issue fresh, no Range */
            continue;
        }
        if (status != 200 && status != 206) {
            ESP_LOGE(TAG, "dl: HTTP %d for %s", status, current_url);
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return false;
        }
        /* A server honoring Range returns 206 and the response length is only
         * the remaining suffix.  If it ignores Range (200), restart safely. */
        bool resumed = (status == 206 && resume_offset > 0);
        long base_offset = resumed ? resume_offset : 0;
        /* Full file size = resume offset + remaining suffix.  The progress
         * callback must divide total bytes against THIS, not content_len,
         * otherwise a resumed download shows 100% far too early. */
        long full_size = content_len > 0 ? base_offset + content_len : 0;

        ESP_LOGI(TAG, "dl: %s → HTTP %d, len=%d%s", current_url, status, content_len,
                 resumed ? " (resume)" : "");
        FILE *f = fopen(file_path, resumed ? "ab" : "wb");
        if (!f) {
            ESP_LOGE(TAG, "dl: cannot open %s", file_path);
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return false;
        }

        /* Heap buffer — 8KB on task stack would risk overflow. PSRAM to
         * conserve scarce internal DRAM. */
        char *buf = heap_caps_malloc(8192, MALLOC_CAP_SPIRAM);
        int total = (int)base_offset, last_log = total;
        bool first_chunk = true;
        bool aborted = false;
        bool caller_abort = false;
        int64_t read_us = 0, write_us = 0;   /* diagnostic: network vs SD split */
        int64_t win_start_us = esp_timer_get_time();  /* speed-window start */
        int     win_bytes    = 0;                      /* bytes since window start */
        if (buf) {
            while (1) {
                int64_t t0 = esp_timer_get_time();
                int n = esp_http_client_read(client, buf, 8192);
                read_us += esp_timer_get_time() - t0;
                if (n <= 0) break;
                if (first_chunk) {
                    ESP_LOGI(TAG, "dl: streaming started");
                }
                t0 = esp_timer_get_time();
                bool wok = (fwrite(buf, 1, n, f) == (size_t)n);
                write_us += esp_timer_get_time() - t0;
                if (!wok) { aborted = true; break; }
                if (first_chunk) {
                    /* Marker placed AFTER the first SD write: if the log ends at
                     * "streaming started" without this line, the transfer is
                     * blocked in fwrite (SD/exFAT write) — not in the network
                     * read (which has a 15 s transport timeout). */
                    ESP_LOGI(TAG, "dl: first chunk written (%d bytes)", n);
                    first_chunk = false;
                }
                total     += n;
                win_bytes += n;
                /* Briefly yield every ~192KB so SPI LCD can grab the
                 * shared GDMA controller for page transitions.  1 ms
                 * overhead is negligible vs several-MB downloads. */
                if ((total & 0x2FFFF) == 0) vTaskDelay(1);

                /* ~500ms sliding window → instantaneous speed (bytes/sec) */
                int speed_bps = 0;
                int64_t now_us = esp_timer_get_time();
                int64_t win_us = now_us - win_start_us;
                if (win_us >= 500000) {
                    speed_bps = (int)((int64_t)win_bytes * 1000000 / win_us);
                    win_start_us = now_us;
                    win_bytes    = 0;
                }

                /* Check cancel/pause on EVERY chunk — not just the 500ms speed
                 * tick — so Delete/Pause stops the transfer immediately (by the
                 * next 8 KB read) instead of up to 500 ms later. The callback
                 * skips its speed smoothing when speed_bps is 0, so calling it
                 * between window boundaries is cheap. */
                if (progress_cb && !progress_cb(total, (int)full_size, speed_bps)) {
                    ESP_LOGW(TAG, "dl: soft-aborted by caller");
                    caller_abort = true;
                    break;
                }

                if (total - last_log >= 256 * 1024) {
                    ESP_LOGI(TAG, "dl: %d KB (read %lldms / write %lldms)", total / 1024,
                             (long long)(read_us / 1000), (long long)(write_us / 1000));
                    last_log = total;
                }
            }
            free(buf);
        }
        if (fclose(f) != 0) aborted = true;

        /* With chunked/unknown-length responses, a read returning 0 is not
         * sufficient evidence of a clean EOF: the connection may have been
         * reset mid-transfer. Ask esp_http_client whether all response data
         * was received before accepting the file. */
        bool complete_received = esp_http_client_is_complete_data_received(client);

        esp_http_client_close(client);
        esp_http_client_cleanup(client);

        if (aborted) {
            unlink(file_path);
            ESP_LOGW(TAG, "dl: removed partial file %s", file_path);
            return false;
        }
        if (caller_abort) {
            /* Soft abort (pause / exit / yield-to-audio): keep the verified
             * prefix so the next attempt resumes via Range instead of
             * restarting from 0. (A hard user *cancel* still removes the file:
             * the worker unlinks it after the task record is gone.) */
            ESP_LOGI(TAG, "dl: kept partial %s (%d bytes) for resume", file_path, total);
            return false;
        }

        int expected_total = content_len > 0 ? (int)base_offset + content_len : 0;
        /* Accept `total >= expected_total` (not `==`) because a proxy may
         * under-declare Content-Length and stream more bytes than promised;
         * the read loop then ends at a clean EOF with total past expected. */
        if (total > 0 && (content_len > 0 ? total >= expected_total : complete_received)) {
            ESP_LOGI(TAG, "dl: saved %d bytes to %s", total, file_path);
            return true;
        } else {
            if (content_len > 0 && total != expected_total)
                ESP_LOGE(TAG, "dl: truncated response (%d/%d bytes)", total, expected_total);
            /* Keep the verified prefix so the next attempt can use Range. */
            return false;
        }
    }

    ESP_LOGE(TAG, "dl: too many redirects for %s", url);
    return false;
}
