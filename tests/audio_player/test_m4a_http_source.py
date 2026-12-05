"""Compile the production HTTP adapter against fault-injected esp_http_client stubs.

Requires host GCC (MinGW on Windows); does not emulate Extractor or AAC decoding.
"""
from pathlib import Path
import shutil
import subprocess
import tempfile


HEADERS = {
    "esp_err.h": """#pragma once
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM -2
""",
    "esp_log.h": """#pragma once
#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGE(tag, ...) ((void)(tag))
""",
    "esp_crt_bundle.h": "#pragma once\nint esp_crt_bundle_attach(void *unused);\n",
    "esp_http_client.h": """#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
typedef struct client *esp_http_client_handle_t;
typedef struct { int event_id; void *user_data; char *header_key; char *header_value; } esp_http_client_event_t;
typedef struct {
 const char *url; int timeout_ms, buffer_size, buffer_size_tx;
 int (*crt_bundle_attach)(void *); bool disable_auto_redirect;
 esp_err_t (*event_handler)(esp_http_client_event_t *); void *user_data;
} esp_http_client_config_t;
#define HTTP_EVENT_ON_HEADER 1
esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *);
esp_err_t esp_http_client_close(esp_http_client_handle_t);
esp_err_t esp_http_client_cleanup(esp_http_client_handle_t);
esp_err_t esp_http_client_set_header(esp_http_client_handle_t, const char *, const char *);
esp_err_t esp_http_client_open(esp_http_client_handle_t, int);
int64_t esp_http_client_fetch_headers(esp_http_client_handle_t);
int esp_http_client_get_status_code(esp_http_client_handle_t);
esp_err_t esp_http_client_set_redirection(esp_http_client_handle_t);
bool esp_http_client_is_chunked_response(esp_http_client_handle_t);
bool esp_http_client_is_complete_data_received(esp_http_client_handle_t);
int esp_http_client_read(esp_http_client_handle_t, char *, int);
""",
}

HARNESS = r"""
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "http_source.h"
enum { GOOD, IGNORE_RANGE, WRONG_RANGE, TRUNCATED, RESIZED, NOT_FOUND, REDIRECT };
static int mode;
struct client { esp_http_client_config_t cfg; unsigned requested, pos, total, opens; int status; };
int esp_crt_bundle_attach(void *p) { return 0; }
esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *cfg) {
    struct client *c = calloc(1, sizeof(*c)); c->cfg = *cfg; return c;
}
int esp_http_client_close(struct client *c) { return 0; }
int esp_http_client_cleanup(struct client *c) { free(c); return 0; }
int esp_http_client_set_header(struct client *c, const char *key, const char *value) {
    if (!strcmp(key, "Range")) assert(sscanf(value, "bytes=%u-", &c->requested) == 1);
    return 0;
}
int esp_http_client_open(struct client *c, int len) {
    ++c->opens;
    c->pos = c->requested;
    c->total = mode == RESIZED && c->opens > 1 ? 2000 : 1000;
    c->status = mode == NOT_FOUND ? 404 : mode == IGNORE_RANGE ? 200 :
                mode == REDIRECT && c->opens == 1 ? 302 : 206;
    if (c->status == 200) c->pos = 0;
    return 0;
}
int64_t esp_http_client_fetch_headers(struct client *c) {
    if (c->status == 206) {
        char value[100];
        unsigned first = c->requested + (mode == WRONG_RANGE && c->opens > 1 ? 1 : 0);
        snprintf(value, sizeof(value), "bytes %u-%u/%u", first, c->total - 1, c->total);
        esp_http_client_event_t event = { HTTP_EVENT_ON_HEADER, c->cfg.user_data, "Content-Range", value };
        c->cfg.event_handler(&event);
    }
    return c->total - c->pos;
}
int esp_http_client_get_status_code(struct client *c) { return c->status; }
int esp_http_client_set_redirection(struct client *c) { return 0; }
bool esp_http_client_is_chunked_response(struct client *c) { return false; }
bool esp_http_client_is_complete_data_received(struct client *c) { return c->pos == c->total; }
int esp_http_client_read(struct client *c, char *buf, int size) {
    if (mode == TRUNCATED && c->pos >= 500) return 0;
    int n = size < 7 ? size : 7; /* Force many short TCP reads. */
    if ((unsigned)n > c->total - c->pos) n = c->total - c->pos;
    for (int i = 0; i < n; ++i) buf[i] = (unsigned char)c->pos++;
    return n;
}
static bool abort_flag;
static bool aborted(void *arg){return *(bool *)arg;}
int main(void) {
    http_source_ctx_t ctx;
    unsigned char data[1200];
    mode = GOOD;
    assert(http_source_open(&ctx, "http://fixture/test.m4a") == 0);
    assert(ctx.total_size == 1000);
    assert(http_source_read(data, 13, &ctx) == 13);
    for (int i = 0; i < 13; ++i) assert(data[i] == i);
    assert(http_source_seek(900, &ctx) == 0);
    assert(http_source_read(data, 200, &ctx) == 100);
    for (int i = 0; i < 100; ++i) assert(data[i] == (unsigned char)(900 + i));
    assert(http_source_read(data, 1, &ctx) == 0);
    assert(http_source_seek(0, &ctx) == 0);
    assert(http_source_read(data, 1, &ctx) == 1 && data[0] == 0);
    assert(http_source_seek(1000, &ctx) == 0);
    assert(http_source_read(data, 1, &ctx) == 0);
    assert(http_source_seek(1001, &ctx) < 0);
    http_source_close(&ctx);
    int failures[] = { IGNORE_RANGE, WRONG_RANGE, RESIZED };
    for (int i = 0; i < 3; ++i) {
        mode = failures[i];
        assert(http_source_open(&ctx, "http://fixture/test.m4a") == 0);
        assert(http_source_seek(123, &ctx) < 0);
        assert(ctx.failed && http_source_read(data, 1, &ctx) < 0);
        http_source_close(&ctx);
    }
    mode = TRUNCATED;
    assert(http_source_open(&ctx, "http://fixture/test.m4a") == 0);
    assert(http_source_read(data, 1000, &ctx) < 0 && ctx.failed);
    http_source_close(&ctx);
    mode = NOT_FOUND;
    assert(http_source_open(&ctx, "http://fixture/test.m4a") < 0);
    http_source_close(&ctx);
    mode = REDIRECT;
    assert(http_source_open(&ctx, "http://fixture/test.m4a") == 0);
    assert(ctx.requests == 2 && http_source_read(data, 10, &ctx) == 10);
    http_source_close(&ctx);
    mode = GOOD;
    abort_flag=true;
    assert(http_source_open_ex(&ctx,"https://fixture/audio.m4a",aborted,&abort_flag)<0);
    assert(ctx.client==NULL);
    http_source_close(&ctx);
    abort_flag=false;
    assert(http_source_open_ex(&ctx,"https://fixture/audio.m4a",aborted,&abort_flag)==0);
    abort_flag=true;
    assert(http_source_read(data,13,&ctx)<0);
    assert(http_source_seek(100,&ctx)<0);
    assert(ctx.client!=NULL); /* Caller cancellation never closes worker-owned client. */
    http_source_close(&ctx);assert(ctx.client==NULL);
    puts("HTTP adapter: short reads, seeks, EOF, ignored/wrong ranges, resize, truncation, 404, redirect passed");
}
"""


def main():
    compiler = shutil.which("gcc")
    if not compiler:
        raise SystemExit("Host GCC required (MinGW gcc on Windows)")
    source = Path(__file__).resolve().parents[2] / "system/audio_player"
    with tempfile.TemporaryDirectory(prefix="t_m4a_http_") as directory:
        temp = Path(directory)
        for name, content in HEADERS.items():
            (temp / name).write_text(content, encoding="utf-8")
        (temp / "harness.c").write_text(HARNESS, encoding="utf-8")
        binary = temp / "test_http.exe"
        subprocess.run([compiler, "-std=c11", "-DCONFIG_M4A_HTTP_RANGE=1",
                        "-I", str(temp), "-I", str(source), str(source / "http_source.c"),
                        str(temp / "harness.c"), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    main()
