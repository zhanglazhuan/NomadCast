#include "http_source.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <strings.h>

static const char *TAG = "m4a_http";

/* Number of extra read attempts after a transport timeout (EAGAIN) before the
 * stream is declared dead.  Each attempt blocks a further `timeout_ms` (5s),
 * so this tolerates a brief CDN/WiFi stall without stopping the episode. */
#define HTTP_READ_STALL_RETRIES 12
static bool cancelled(http_source_ctx_t *ctx) { return ctx->cancelled && ctx->cancelled(ctx->cancel_arg); }

static esp_err_t on_http_event(esp_http_client_event_t *event) {
    http_source_ctx_t *ctx = event->user_data;
    if (event->event_id == HTTP_EVENT_ON_HEADER && strcasecmp(event->header_key, "Content-Range") == 0) {
        uint64_t first, last, total;
        if (sscanf(event->header_value, "bytes %" SCNu64 "-%" SCNu64 "/%" SCNu64, &first, &last, &total) ==
                3 &&
            first <= last && last < total && total <= UINT32_MAX) {
            ctx->range_seen = true;
            ctx->range_start = first;
            ctx->range_end = last;
            ctx->range_total = total;
        }
    }
    return ESP_OK;
}

/* Each seek opens a new bounded-memory HTTP response. Never fall back to
 * downloading/discarding an entire file when a server ignores Range. */
static esp_err_t request_at(http_source_ctx_t *ctx, uint32_t position) {
    if (cancelled(ctx))
        return ESP_FAIL;
    esp_http_client_close(ctx->client);
    char range[48];
    snprintf(range, sizeof(range), "bytes=%" PRIu32 "-", position);
    esp_err_t ret = esp_http_client_set_header(ctx->client, "Accept-Encoding", "identity");
    if (ret != ESP_OK)
        return ret;
    ret = esp_http_client_set_header(ctx->client, "Range", range);
    if (ret != ESP_OK)
        return ret;
    for (int redirect = 0; redirect < 6; ++redirect) {
        if (cancelled(ctx))
            return ESP_FAIL;
        ctx->range_seen = false;
        ++ctx->requests;
        ret = esp_http_client_open(ctx->client, 0);
        if (ret != ESP_OK)
            return ret;
        int64_t length = esp_http_client_fetch_headers(ctx->client);
        if (length < 0 || cancelled(ctx))
            return ESP_FAIL;
        int status = esp_http_client_get_status_code(ctx->client);
        if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
            ret = esp_http_client_set_redirection(ctx->client);
            esp_http_client_close(ctx->client);
            if (ret != ESP_OK)
                return ret;
            continue;
        }
        ESP_LOGI(TAG, "GET offset=%" PRIu32 " status=%d length=%" PRId64, position, status, length);
        uint32_t total = 0;
        if (status == 206 && ctx->range_seen && ctx->range_start == position &&
            ctx->range_end == ctx->range_total - 1) {
            total = ctx->range_total;
        } else if (status == 200 && position == 0 && length > 0 && length <= UINT32_MAX) {
            total = length;
        } else if (!(status == 200 && position == 0 && esp_http_client_is_chunked_response(ctx->client))) {
            ESP_LOGE(TAG, "Invalid response; nonzero seek requires matching 206 Content-Range");
            return ESP_FAIL;
        }
        if (ctx->size_known && total != ctx->total_size) {
            ESP_LOGE(TAG, "Resource size changed during playback");
            return ESP_FAIL;
        }
        ctx->position = position;
        ctx->total_size = total;
        ctx->size_known = total != 0;
        return ESP_OK;
    }
    return ESP_FAIL;
}

esp_err_t http_source_open(http_source_ctx_t *ctx, const char *url) {
    return http_source_open_ex(ctx, url, NULL, NULL);
}
esp_err_t http_source_open_ex(http_source_ctx_t *ctx, const char *url, bool (*abort_cb)(void *), void *arg) {
    *ctx = (http_source_ctx_t){.cancelled = abort_cb, .cancel_arg = arg};
    if (!url || cancelled(ctx))
        return ESP_FAIL;
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 5000,
        .buffer_size = 4096,
        .buffer_size_tx = 1024,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true,
        .event_handler = on_http_event,
        .user_data = ctx,
    };
    ctx->client = esp_http_client_init(&cfg);
    if (!ctx->client)
        return ESP_ERR_NO_MEM;
    esp_err_t ret = request_at(ctx, 0);
    if (ret != ESP_OK)
        ctx->failed = true;
    return ret;
}

int http_source_read(void *buffer, uint32_t size, void *opaque) {
    http_source_ctx_t *ctx = opaque;
    if (ctx->failed || cancelled(ctx) || size > INT_MAX)
        return -1;
    uint32_t received = 0;
    while (received < size) {
        if (cancelled(ctx))
            return -1;
        if (ctx->size_known && ctx->position == ctx->total_size)
            break;
        uint32_t wanted = size - received;
        if (ctx->size_known && wanted > ctx->total_size - ctx->position)
            wanted = ctx->total_size - ctx->position;
        int n = esp_http_client_read(ctx->client, (char *)buffer + received, wanted);
        if (n == -ESP_ERR_HTTP_EAGAIN) {
            /* Transient stall — the TLS transport timed out (EAGAIN) with the
             * connection still open.  esp_http_client_read() reports this as a
             * NEGATIVE return (-ESP_ERR_HTTP_EAGAIN), not 0, so it would
             * otherwise fall into the fatal "Read error" branch below.  Re-read
             * a bounded number of times instead of tearing the pipeline down:
             * a brief CDN/WiFi stall then just goes silent for a few seconds
             * and resumes, rather than stopping the episode mid-play. */
            int stall;
            for (stall = 0; stall < HTTP_READ_STALL_RETRIES; ++stall) {
                if (cancelled(ctx))
                    return -1;
                n = esp_http_client_read(ctx->client, (char *)buffer + received, wanted);
                if (n != -ESP_ERR_HTTP_EAGAIN)
                    break;   /* data arrived, a real error, or clean EOF */
            }
            if (n == -ESP_ERR_HTTP_EAGAIN) {
                ESP_LOGW(TAG, "Read stalled (timeout) at offset=%" PRIu32 " after %d retries",
                         ctx->position, HTTP_READ_STALL_RETRIES);
                ctx->failed = true;
                return -1;
            }
        }
        if (n < 0) {
            ESP_LOGE(TAG, "Read error at offset=%" PRIu32, ctx->position);
            ctx->failed = true;
            return -1;
        }
        if (n == 0 && !esp_http_client_is_complete_data_received(ctx->client)) {
            /* Server signalled EOF before Content-Length was reached — a
             * truncated response.  This is not a transient stall; fail so the
             * caller can decide whether to reconnect. */
            ESP_LOGE(TAG, "Read truncated at offset=%" PRIu32, ctx->position);
            ctx->failed = true;
            return -1;
        }
        if (n == 0)
            break;
        if ((uint32_t)n > wanted || (uint32_t)n > UINT32_MAX - ctx->position) {
            ctx->failed = true;
            return -1;
        }
        received += n;
        ctx->position += n;
        ctx->bytes_read += n;
    }
    return received;
}

int http_source_seek(uint32_t position, void *opaque) {
    http_source_ctx_t *ctx = opaque;
    if (ctx->failed || cancelled(ctx) || (ctx->size_known && position > ctx->total_size))
        return -1;
    if (position == ctx->position)
        return 0;
    ++ctx->seeks;
    if (ctx->size_known && position == ctx->total_size) {
        ctx->position = position;
        esp_http_client_close(ctx->client);
        return 0;
    }
    if (request_at(ctx, position) != ESP_OK) {
        ctx->failed = true;
        return -1;
    }
    return 0;
}

uint32_t http_source_size(void *opaque) { return ((http_source_ctx_t *)opaque)->total_size; }

void http_source_close(http_source_ctx_t *ctx) {
    if (ctx->client)
        esp_http_client_cleanup(ctx->client);
    ctx->client = NULL;
}
