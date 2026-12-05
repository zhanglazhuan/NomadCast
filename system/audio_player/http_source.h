#pragma once
#include "esp_err.h"
#include "esp_http_client.h"
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    esp_http_client_handle_t client;
    bool (*cancelled)(void *);
    void *cancel_arg;
    uint32_t position;
    uint32_t total_size;
    uint32_t requests;
    uint32_t seeks;
    uint64_t bytes_read;
    bool size_known;
    bool failed;
    bool range_seen;
    uint32_t range_start;
    uint32_t range_end;
    uint32_t range_total;
} http_source_ctx_t;

esp_err_t http_source_open(http_source_ctx_t *ctx, const char *url);
void http_source_close(http_source_ctx_t *ctx);
int http_source_read(void *buffer, uint32_t size, void *opaque);
int http_source_seek(uint32_t position, void *opaque);
uint32_t http_source_size(void *opaque);

/* Cancellation is checked on the source worker, never closing its client from another task. */
esp_err_t http_source_open_ex(http_source_ctx_t *ctx, const char *url, bool (*cancelled)(void *), void *arg);
