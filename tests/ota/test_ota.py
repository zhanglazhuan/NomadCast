"""Compile the real OTA service with IDF fault injection and real cJSON.

Run: python tests/ota/test_ota.py (gcc and ESP-IDF cJSON sources required).
No device, network, Flash write or NVS erase is performed.
"""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
IDF = Path(os.environ.get("IDF_PATH", "C:/Espressif/frameworks/esp-idf-v5.5.3"))
CJSON = IDF / "components/json/cJSON"

MOCK = r'''
#pragma once
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ota.h"
#include "ota_contract.h"
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NVS_NOT_FOUND 1
#define ESP_ERR_HTTPS_OTA_IN_PROGRESS 2
#define NVS_READWRITE 0
#define pdPASS 1
#define pdMS_TO_TICKS(n) (n)
#define taskYIELD() ((void)0)
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(x) ((void)(x))
#define portEXIT_CRITICAL(x) ((void)(x))
#define ESP_LOGE(tag, ...) ((void)(tag))
#define ESP_LOGI(tag, ...) ((void)(tag))
typedef struct {
    uint32_t magic, secure, reserved[2];
    char version[32], project_name[32], time[16], date[16], idf[32];
    uint8_t app_elf_sha256[32], tail[80];
} esp_app_desc_t;
_Static_assert(sizeof(esp_app_desc_t) == 256, "app desc");
typedef struct { uint8_t bytes[24]; } esp_image_header_t;
typedef struct { uint8_t bytes[8]; } esp_image_segment_header_t;
typedef struct { int id; } esp_partition_t;
typedef int esp_ota_img_states_t;
#define ESP_OTA_IMG_PENDING_VERIFY 1
typedef int nvs_handle_t;
typedef struct http_client *esp_http_client_handle_t;
typedef struct {
    int event_id, data_len; void *data, *user_data; esp_http_client_handle_t client;
} esp_http_client_event_t;
enum { HTTP_EVENT_ON_DATA, HTTP_EVENT_ERROR, HTTP_EVENT_ON_CONNECTED, HTTP_EVENT_ON_FINISH, HTTP_EVENT_DISCONNECTED, HTTP_EVENT_REDIRECT };
typedef struct {
    const char *url; esp_err_t (*event_handler)(esp_http_client_event_t *);
    void *user_data; int timeout_ms, buffer_size;
} esp_http_client_config_t;
struct http_client { esp_http_client_config_t cfg; };
typedef void *esp_https_ota_handle_t;
typedef struct {
    const esp_http_client_config_t *http_config;
    esp_err_t (*http_client_init_cb)(esp_http_client_handle_t); bool bulk_flash_erase;
} esp_https_ota_config_t;

static int64_t clock_us;
static int boot_state, confirm_calls, confirm_error, rollback_calls, restart_calls;
static bool nvs_error, nvs_set_error, nvs_commit_error, blob_present, invalid_present;
static uint8_t persistent_blob[128], staged_blob[128];
static esp_app_desc_t running_desc, incoming_desc, invalid_desc;
static nomadcast_ota_contract_t incoming_contract;
static esp_partition_t running_partition = {0}, target_partition = {1}, invalid_partition = {2};
static bool target_conflict, partition_read_error, http_init_fail, task_fail, http_cleaned;
static int http_mode, http_status = 200, http_requests, begin_error, download_error, finish_error;
static int aborts, finishes, writes, callbacks, nested_callbacks;
static bool incomplete, cancel_in_download;
static const char *response = "{\"version\":\"1.1.0\",\"url\":\"http://test/fw.bin\"}";
static void (*queued_task)(void *), (*guard_task)(void *);
static void *queued_arg;
static jmp_buf task_exit;
static int64_t esp_timer_get_time(void) { return clock_us; }
static inline const char *esp_err_to_name(int err) { (void)err; return "mock"; }
static const esp_app_desc_t *esp_app_get_description(void) { return &running_desc; }
static const esp_partition_t *esp_ota_get_running_partition(void) { return &running_partition; }
static const esp_partition_t *esp_ota_get_next_update_partition(const void *p) {
    (void)p; return target_conflict ? &running_partition : &target_partition;
}
static const esp_partition_t *esp_ota_get_last_invalid_partition(void) { return invalid_present ? &invalid_partition : NULL; }
static int esp_ota_get_state_partition(const esp_partition_t *p, int *state) { (void)p; *state = boot_state; return 0; }
static int esp_ota_get_partition_description(const esp_partition_t *p, esp_app_desc_t *desc) {
    (void)p; *desc = invalid_desc; return 0;
}
static int esp_ota_mark_app_valid_cancel_rollback(void) { ++confirm_calls; return confirm_error; }
static void esp_restart(void) { ++restart_calls; longjmp(task_exit, 1); }
static int esp_ota_mark_app_invalid_rollback_and_reboot(void) { ++rollback_calls; esp_restart(); return 0; }
static int nvs_open(const char *ns, int mode, int *h) { assert(!strcmp(ns, "ota_recovery")); (void)mode; *h = 1; return nvs_error ? -1 : 0; }
static int nvs_get_blob(int h, const char *key, void *out, size_t *size) {
    (void)h; (void)key; if (!blob_present) return ESP_ERR_NVS_NOT_FOUND;
    assert(*size == sizeof(persistent_blob)); memcpy(out, persistent_blob, *size); return 0;
}
static int nvs_set_blob(int h, const char *key, const void *in, size_t size) {
    (void)h; (void)key; assert(size == sizeof(persistent_blob));
    if (nvs_set_error) return -1;
    memcpy(staged_blob, in, size); return 0;
}
static int nvs_commit(int h) {
    (void)h; if (nvs_commit_error) return -1;
    memcpy(persistent_blob, staged_blob, sizeof(persistent_blob)); blob_present=true; return 0;
}
static void nvs_close(int h) { (void)h; }
static int flash_get_device_id(char *out, size_t n) { snprintf(out, n, "123456789ABC"); return 12; }
static int esp_http_client_set_header(esp_http_client_handle_t h, const char *k, const char *v) {
    (void)h; assert(!strcmp(k, "X-Device-Id") && !strcmp(v, "123456789ABC")); return 0;
}
static esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *cfg) {
    if (http_init_fail) return NULL;
    struct http_client *c = malloc(sizeof(*c)); c->cfg = *cfg; http_cleaned = false; return c;
}
static void nested_cb(ota_check_result_t r, const char *v, const char *c, const char *u, const char *d, void *a) {
    (void)v; (void)c; (void)u; (void)d; (void)a; assert(r == OTA_CHECK_ERROR_BUSY); ++nested_callbacks;
}
static int esp_http_client_perform(esp_http_client_handle_t h) {
    ++http_requests;
    ota_check("http://test/check", nested_cb, NULL); /* operation already reserved */
    esp_http_client_event_t evt = {.user_data=h->cfg.user_data, .client=h};
    if (http_mode == 1) {
        evt.event_id=HTTP_EVENT_ERROR; h->cfg.event_handler(&evt); h->cfg.event_handler(&evt); return -1;
    }
    if (http_mode == 2) return -1; /* no error event */
    evt.event_id=HTTP_EVENT_ON_CONNECTED; h->cfg.event_handler(&evt);
    evt.event_id=HTTP_EVENT_ON_DATA; evt.data=(void *)response; evt.data_len=(int)strlen(response);
    h->cfg.event_handler(&evt);
    evt.event_id=HTTP_EVENT_ON_FINISH; h->cfg.event_handler(&evt); return 0;
}
static int esp_http_client_get_status_code(esp_http_client_handle_t h) { (void)h; return http_status; }
static void esp_http_client_cleanup(esp_http_client_handle_t h) {
    /* Cleanup can also emit an error: context must still exist. */
    esp_http_client_event_t evt = {.user_data=h->cfg.user_data, .client=h,
        .event_id=http_mode == 1 ? HTTP_EVENT_ERROR : HTTP_EVENT_DISCONNECTED};
    h->cfg.event_handler(&evt); http_cleaned=true; free(h);
}
static int xTaskCreate(void (*fn)(void *), const char *name, unsigned stack, void *arg, int priority, void *out) {
    (void)stack; (void)priority; (void)out;
    if (task_fail) return 0;
    if (!strcmp(name, "ota_guard")) guard_task=fn;
    else { assert(!queued_task); queued_task=fn; queued_arg=arg; }
    return pdPASS;
}
static void vTaskDelete(void *p) { (void)p; longjmp(task_exit, 1); }
static void vTaskDelay(unsigned ticks) { clock_us += (int64_t)ticks * 1000; }
static int esp_partition_read(const esp_partition_t *p, size_t off, void *out, size_t size) {
    assert(p == &target_partition && off == 288 && size == sizeof(incoming_contract));
    memcpy(out, &incoming_contract, size); return partition_read_error ? -1 : 0;
}
static int esp_https_ota_begin(const esp_https_ota_config_t *cfg, void **handle) {
    if (begin_error) return -1;
    assert(cfg->http_client_init_cb); *handle=(void *)1; return 0;
}
static int esp_https_ota_get_img_desc(void *h, esp_app_desc_t *out) { assert(h); *out=incoming_desc; return 0; }
static int esp_https_ota_perform(void *h) { assert(h); ++writes; if (cancel_in_download) ota_cancel(); return download_error ? -1 : 0; }
static int esp_https_ota_get_image_size(void *h) { assert(h); return 100; }
static int esp_https_ota_get_image_len_read(void *h) { assert(h); return 100; }
static bool esp_https_ota_is_complete_data_received(void *h) { assert(h); return !incomplete; }
static int esp_https_ota_abort(void *h) { assert(h); ++aborts; return 0; }
static int esp_https_ota_finish(void *h) { assert(h); ++finishes; return finish_error ? -1 : 0; }
'''

TEST = r'''
#include "OTA_SOURCE"
static int prepare_calls, releases;
static ota_prepare_result_t preparation = OTA_PREPARE_READY;
static ota_prepare_result_t prepare(void) { ++prepare_calls; return preparation; }
static void release(void) { ++releases; }
static void reset_service(bool pending) {
    s_ota_ctx=(ota_ctx_t){.boot_lock=portMUX_INITIALIZER_UNLOCKED, .progress=-1};
    clock_us=1; boot_state=pending ? ESP_OTA_IMG_PENDING_VERIFY : 0;
    queued_task=NULL; guard_task=NULL; task_fail=false;
    preparation=OTA_PREPARE_READY; prepare_calls=releases=0;
    confirm_calls=confirm_error=rollback_calls=restart_calls=0;
    memset(&running_desc, 0, sizeof(running_desc));
    strcpy(running_desc.version, "1.0.0"); strcpy(running_desc.project_name, "NomadCast");
    incoming_desc=running_desc; strcpy(incoming_desc.version, "1.1.0"); memset(incoming_desc.app_elf_sha256, 7, 32);
    incoming_contract=g_nomadcast_ota_contract;
    target_conflict=partition_read_error=false;
    begin_error=download_error=finish_error=0; incomplete=cancel_in_download=false;
    aborts=finishes=writes=0;
    ota_init(); assert(confirm_calls == 0);
    ota_runtime_hooks_t hooks={prepare, release}; ota_set_runtime_hooks(&hooks);
    ota_boot_ready(true);
}
static void run_worker(void) {
    void (*fn)(void *)=queued_task; void *arg=queued_arg; assert(fn); queued_task=NULL;
    if (!setjmp(task_exit)) fn(arg);
}
static void check_cb(ota_check_result_t result, const char *v, const char *c, const char *u, const char *d, void *arg) {
    (void)v; (void)c; (void)u; (void)d;
    assert(result == *(ota_check_result_t *)arg); ++callbacks;
    assert(http_cleaned || http_init_fail); assert(ota_get_state() == OTA_STATE_IDLE);
}
static void check(ota_check_result_t expected) {
    callbacks=nested_callbacks=http_requests=0;
    ota_check("http://test/check", check_cb, &expected);
    assert(callbacks == 1); assert(http_requests == (http_init_fail ? 0 : 1));
    assert(nested_callbacks == http_requests);
}
static void install_failure(void) {
    assert(ota_start_install("http://test/fw.bin", "1.1.0"));
    assert(!ota_start_install("http://test/other.bin", "1.2.0"));
    ota_process(); assert(ota_get_state() == OTA_STATE_INSTALLING); run_worker();
    assert(ota_get_state() == OTA_STATE_FAILED && ota_get_progress() == -2);
    assert(releases == 0); ota_process(); assert(releases == 1 && !ota_is_busy());
    assert(restart_calls == 0);
}
int main(void) {
    reset_service(false);
    http_mode=1; check(OTA_CHECK_ERROR_NETWORK); /* ERROR twice + cleanup ERROR */
    http_mode=2; check(OTA_CHECK_ERROR_NETWORK); /* failure without event */
    http_mode=0; http_init_fail=true; check(OTA_CHECK_ERROR_NETWORK); http_init_fail=false;
    http_status=404; check(OTA_CHECK_ERROR_NO_FIRMWARE);
    http_status=500; check(OTA_CHECK_ERROR_NETWORK);
    http_status=200; check(OTA_CHECK_UPDATE_AVAILABLE);
    response="{bad"; check(OTA_CHECK_ERROR_PARSE);
    response="{\"version\":\"1.1.0\",\"url\":\"http://test/fw.bin\"}garbage"; check(OTA_CHECK_ERROR_PARSE);
    response="{\"version\":\"1.1.0\",\"url\":17}"; check(OTA_CHECK_ERROR_PARSE);
    char oversized[5000]; memset(oversized, 'x', sizeof(oversized)-1); oversized[4999]=0;
    response=oversized; check(OTA_CHECK_ERROR_PARSE);
    puts("HTTP ownership: repeated/missing ERROR, cleanup events, 404/500, malformed/oversized JSON, busy reentry passed");

    reset_service(true); assert(guard_task && ota_boot_verifying());
    assert(!ota_start_install("http://test/fw.bin", "1.1.0"));
    for (int i=0; i<29; ++i) { clock_us+=1000000; ota_process(); assert(!confirm_calls); }
    clock_us+=1000000; ota_process(); assert(confirm_calls == 1 && !ota_boot_verifying());
    ota_process(); assert(confirm_calls == 1);
    reset_service(true); ota_boot_ready(false);
    if (!setjmp(task_exit)) ota_process(); assert(rollback_calls == 1 && !confirm_calls);
    reset_service(true); confirm_error=-1; clock_us+=30000000;
    if (!setjmp(task_exit)) ota_process(); assert(restart_calls == 1 && ota_boot_verifying());
    reset_service(true); s_ota_ctx.boot_ready=false; clock_us+=OTA_STARTUP_US+1;
    if (!setjmp(task_exit)) guard_task(NULL); assert(restart_calls == 1 && !confirm_calls);
    reset_service(true); clock_us+=OTA_HEARTBEAT_US+1;
    if (!setjmp(task_exit)) guard_task(NULL); assert(restart_calls == 1 && !confirm_calls);
    reset_service(true); s_ota_ctx.initialized=false; task_fail=true;
    if (!setjmp(task_exit)) ota_init(); assert(restart_calls == 1 && !confirm_calls);
    puts("Boot acceptance: 30s healthy loop, resource/confirmation failure, startup/heartbeat timeout passed");

    reset_service(false); task_fail=true;
    assert(ota_start_install("http://test/fw.bin", "1.1.0")); ota_process();
    assert(ota_get_state() == OTA_STATE_FAILED); ota_process(); assert(releases == 1 && !ota_is_busy());
    reset_service(false); preparation=OTA_PREPARE_WAIT;
    assert(ota_start_install("http://test/fw.bin", "1.1.0")); ota_process(); assert(!queued_task);
    clock_us+=OTA_PREPARE_US+1; ota_process(); ota_process(); assert(releases == 1);
    reset_service(false); preparation=OTA_PREPARE_REJECT;
    assert(ota_start_install("http://test/fw.bin", "1.1.0")); ota_process(); ota_process(); assert(releases == 1 && !writes);
    reset_service(false); ota_cancel(); /* stale cancel must not cancel a new request */
    begin_error=1; install_failure(); assert(!finishes);
    reset_service(false); incomplete=true; install_failure(); assert(aborts == 1 && !finishes);
    reset_service(false); download_error=1; install_failure(); assert(aborts == 1 && !finishes);
    reset_service(false); cancel_in_download=true; install_failure(); assert(aborts == 1 && !finishes);
    reset_service(false); finish_error=1; install_failure(); assert(finishes == 1);
    reset_service(false); incoming_contract.storage++; install_failure(); assert(!finishes);
    reset_service(false); incoming_contract.font_header[0]++; install_failure(); assert(!finishes);
    reset_service(false); incoming_contract.board++; install_failure(); assert(!finishes);
    reset_service(false); incoming_contract.layout++; install_failure(); assert(!finishes);
    reset_service(false); strcpy(incoming_desc.version, "1.2.0"); install_failure(); assert(!writes && !finishes);
    reset_service(false); partition_read_error=true; install_failure(); assert(!finishes);
    reset_service(false); target_conflict=true;
    assert(!ota_start_install("http://test/fw.bin", "1.1.0"));
    assert(!perform_install() && !writes && !finishes && !prepare_calls);
    puts("Install: exclusive request, task failure, prepare rejection/timeout, cancellation, incomplete image, version/board/layout/storage/font gates passed");

    reset_service(false); assert(ota_start_install("http://test/fw.bin", "1.1.0"));
    ota_process(); run_worker(); assert(finishes == 1 && ota_get_progress() == 100);
    assert(ota_get_state() == OTA_STATE_READY_TO_REBOOT && ota_is_busy());
    assert(!ota_start_install("http://test/fw.bin", "1.1.0"));
    ota_process(); clock_us+=1000000;
    if (!setjmp(task_exit)) ota_process(); assert(restart_calls == 1 && releases == 0);
    reset_service(false); task_fail=true; ota_auto_update_check("http://test/check");
    assert(ota_get_state() == OTA_STATE_IDLE && !queued_task);
    response="{\"version\":\"1.1.0\",\"url\":\"http://test/fw.bin\"}";
    reset_service(false); ota_auto_update_check("http://test/check"); run_worker();
    assert(ota_get_state() == OTA_STATE_PREPARING);
    assert(!strcmp(s_ota_ctx.expected_version, "1.1.0") && !strcmp(s_ota_ctx.url, "http://test/fw.bin"));
    ota_process(); run_worker(); assert(ota_get_state() == OTA_STATE_READY_TO_REBOOT);

    invalid_present=true; invalid_desc=incoming_desc;
    reset_service(false); assert(blob_present && image_failed(incoming_desc.app_elf_sha256));
    install_failure(); assert(!writes && !finishes);
    invalid_present=false; reset_service(false); assert(image_failed(incoming_desc.app_elf_sha256));
    nvs_error=true; reset_service(false); assert(!ota_start_install("http://test/fw.bin", "1.1.0"));
    nvs_error=false; invalid_present=true; memset(invalid_desc.app_elf_sha256, 9, 32); nvs_commit_error=true;
    reset_service(false); assert(!ota_start_install("http://test/fw.bin", "1.1.0"));
    nvs_commit_error=false; nvs_set_error=true; memset(invalid_desc.app_elf_sha256, 10, 32);
    reset_service(false); assert(!ota_start_install("http://test/fw.bin", "1.1.0"));
    puts("Recovery: success reboot ownership, auto task failure, durable rejected-build quarantine, fail-closed NVS passed");
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="nomadcast-ota-") as temp:
    work = Path(temp)
    (work / "mock.h").write_text(MOCK, encoding="utf-8")
    for name in ("esp_https_ota.h", "esp_ota_ops.h", "esp_app_desc.h", "esp_app_format.h",
                 "esp_http_client.h", "esp_log.h", "esp_system.h", "esp_timer.h", "nvs.h",
                 "flash_store.h", "freertos/FreeRTOS.h", "freertos/task.h"):
        path = work / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text('#include "mock.h"\n')
    (work / "font_resource_generated.h").write_text('#define FONT_RESOURCE_HEADER_BYTES 0\n')
    (work / "test.c").write_text(TEST.replace("OTA_SOURCE", (ROOT / "system/ota/ota.c").as_posix()))
    executable = work / ("test.exe" if os.name == "nt" else "test")
    subprocess.run([shutil.which("gcc") or "gcc", "-std=c11", "-D_GNU_SOURCE", "-Wall", "-Wextra", "-Werror",
                    "-Wno-misleading-indentation", "-I", str(work), "-I", str(ROOT / "system/ota"),
                    "-I", str(ROOT / "config"), "-I", str(CJSON), str(work / "test.c"),
                    str(CJSON / "cJSON.c"), "-o", str(executable)], check=True)
    subprocess.run([str(executable)], check=True)
