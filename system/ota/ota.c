/* OTA owns network buffers/workers; main owns runtime teardown and reboot. */
#include "ota.h"
#include "ota_contract.h"
#include "font_resource_generated.h"
#include "esp_https_ota.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs.h"
#include "cJSON.h"
#include "flash_store.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "ota";
#define OTA_STARTUP_US (120LL * 1000000)
#define OTA_HEARTBEAT_US (15LL * 1000000)
#define OTA_VERIFY_US (30LL * 1000000)
#define OTA_PREPARE_US (20LL * 1000000)
#define OTA_FAILED_SLOTS 4

/* IDF places this immediately after esp_app_desc_t in segment 0. Referenced
 * below so --gc-sections cannot discard the contract. */
const nomadcast_ota_contract_t g_nomadcast_ota_contract
    __attribute__((section(".rodata_custom_desc"), used)) = {
    NOMADCAST_OTA_CONTRACT_MAGIC, NOMADCAST_OTA_CONTRACT_VERSION,
    NOMADCAST_OTA_BOARD, NOMADCAST_OTA_LAYOUT, NOMADCAST_OTA_STORAGE,
    { FONT_RESOURCE_HEADER_BYTES }
};

typedef struct {
    _Atomic int state, progress;
    _Atomic bool cancel, verifying, boot_ready;
    portMUX_TYPE boot_lock;
    int64_t heartbeat_us, boot_started_us, ready_us, prepare_started_us, reboot_started_us;
    bool initialized, recovery_ok, resources_ok;
    ota_runtime_hooks_t hooks;
    char url[512], expected_version[32];
    uint8_t failed[OTA_FAILED_SLOTS][32];
} ota_ctx_t;
static ota_ctx_t s_ota_ctx = { .boot_lock = portMUX_INITIALIZER_UNLOCKED, .progress = -1 };

static bool reserve(ota_state_t state)
{
    int expected = OTA_STATE_IDLE;
    return s_ota_ctx.initialized && s_ota_ctx.recovery_ok && !s_ota_ctx.verifying &&
        atomic_compare_exchange_strong(&s_ota_ctx.state, &expected, state);
}
ota_state_t ota_get_state(void) { return atomic_load(&s_ota_ctx.state); }
int ota_get_progress(void) { return atomic_load(&s_ota_ctx.progress); }
bool ota_boot_verifying(void) { return atomic_load(&s_ota_ctx.verifying); }
bool ota_is_busy(void)
{
    int state = atomic_load(&s_ota_ctx.state);
    return state != OTA_STATE_IDLE && state != OTA_STATE_CHECKING;
}
void ota_cancel(void) { atomic_store(&s_ota_ctx.cancel, true); }

static int version_compare(const char *a, const char *b)
{
    unsigned va[3] = {0}, vb[3] = {0};
    if (sscanf(a, "%u.%u.%u", &va[0], &va[1], &va[2]) != 3 ||
        sscanf(b, "%u.%u.%u", &vb[0], &vb[1], &vb[2]) != 3) return strcmp(a, b);
    for (int i = 0; i < 3; ++i) if (va[i] != vb[i]) return va[i] > vb[i] ? 1 : -1;
    return 0;
}
static bool valid_url(const char *url)
{
    return url && (strncmp(url, "https://", 8) == 0 || strncmp(url, "http://", 7) == 0);
}
static esp_err_t set_device_id(esp_http_client_handle_t client)
{
    char id[24] = {0};
    if (flash_get_device_id(id, sizeof(id)) > 0)
        return esp_http_client_set_header(client, "X-Device-Id", id);
    return ESP_OK;
}

/* System NVS survives user-settings reset. Never erase on a recovery read error.
 * Checked blob updates/commit; broken recovery storage disables new OTA. */
static bool load_failed_images(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("ota_recovery", NVS_READWRITE, &handle);
    if (err != ESP_OK) return false;
    size_t size = sizeof(s_ota_ctx.failed);
    err = nvs_get_blob(handle, "failed_v1", s_ota_ctx.failed, &size);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        memset(s_ota_ctx.failed, 0, sizeof(s_ota_ctx.failed));
        err = ESP_OK;
    } else if (err == ESP_OK && size != sizeof(s_ota_ctx.failed)) err = ESP_FAIL;
    nvs_close(handle);
    return err == ESP_OK;
}
static bool image_failed(const uint8_t hash[32])
{
    for (int i = 0; i < OTA_FAILED_SLOTS; ++i)
        if (memcmp(hash, s_ota_ctx.failed[i], 32) == 0) return true;
    return false;
}
static bool record_invalid_image(void)
{
    const esp_partition_t *invalid = esp_ota_get_last_invalid_partition();
    if (!invalid) return true;
    esp_app_desc_t desc;
    if (esp_ota_get_partition_description(invalid, &desc) != ESP_OK) return false;
    if (image_failed(desc.app_elf_sha256)) return true;
    memmove(s_ota_ctx.failed[1], s_ota_ctx.failed[0], sizeof(s_ota_ctx.failed) - 32);
    memcpy(s_ota_ctx.failed[0], desc.app_elf_sha256, 32);
    nvs_handle_t handle;
    if (nvs_open("ota_recovery", NVS_READWRITE, &handle) != ESP_OK) return false;
    esp_err_t err = nvs_set_blob(handle, "failed_v1", s_ota_ctx.failed, sizeof(s_ota_ctx.failed));
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err == ESP_OK;
}

/* Independent task detects startup stalls/main-loop stalls even when yielding.
 * Timeout reboots; it never takes UI/storage ownership from another task. */
static void boot_guard_task(void *arg)
{
    (void)arg;
    while (s_ota_ctx.verifying) {
        int64_t now = esp_timer_get_time(), heartbeat;
        portENTER_CRITICAL(&s_ota_ctx.boot_lock);
        heartbeat = s_ota_ctx.heartbeat_us;
        portEXIT_CRITICAL(&s_ota_ctx.boot_lock);
        if ((!s_ota_ctx.boot_ready && now - s_ota_ctx.boot_started_us > OTA_STARTUP_US) ||
            (s_ota_ctx.boot_ready && now - heartbeat > OTA_HEARTBEAT_US)) {
            ESP_LOGE(TAG, "Pending image missed startup/heartbeat deadline; reboot for rollback");
            esp_restart();
        }
        vTaskDelay(pdMS_TO_TICKS(250));
    }
    vTaskDelete(NULL);
}
void ota_init(void)
{
    if (s_ota_ctx.initialized) return;
    s_ota_ctx.recovery_ok = load_failed_images() && record_invalid_image();
    if (!s_ota_ctx.recovery_ok) ESP_LOGE(TAG, "Recovery journal unavailable; OTA disabled");
    esp_ota_img_states_t state;
    const esp_partition_t *running = esp_ota_get_running_partition();
    s_ota_ctx.verifying = esp_ota_get_state_partition(running, &state) == ESP_OK &&
                          state == ESP_OTA_IMG_PENDING_VERIFY;
    s_ota_ctx.boot_started_us = esp_timer_get_time();
    s_ota_ctx.initialized = true;
    if (s_ota_ctx.verifying && xTaskCreate(boot_guard_task, "ota_guard", 3072, NULL, 6, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Cannot supervise pending boot");
        esp_restart();
    }
}
void ota_set_runtime_hooks(const ota_runtime_hooks_t *hooks)
{
    if (hooks) s_ota_ctx.hooks = *hooks;
}
void ota_boot_ready(bool resources_compatible)
{
    s_ota_ctx.resources_ok = resources_compatible;
    s_ota_ctx.ready_us = esp_timer_get_time();
    portENTER_CRITICAL(&s_ota_ctx.boot_lock);
    s_ota_ctx.heartbeat_us = s_ota_ctx.ready_us;
    portEXIT_CRITICAL(&s_ota_ctx.boot_lock);
    s_ota_ctx.boot_ready = true;
}

typedef struct {
    char buffer[4096];
    size_t len;
    bool error, overflow;
} manifest_ctx_t;
static esp_err_t manifest_http_handler(esp_http_client_event_t *evt)
{
    manifest_ctx_t *ctx = evt->user_data;
    /* Events never call the user or release the caller-owned context. */
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data_len > 0) {
        if ((size_t)evt->data_len > sizeof(ctx->buffer) - 1 - ctx->len) {
            ctx->overflow = true;
            return ESP_FAIL;
        }
        memcpy(ctx->buffer + ctx->len, evt->data, evt->data_len);
        ctx->len += evt->data_len;
        ctx->buffer[ctx->len] = 0;
    } else if (evt->event_id == HTTP_EVENT_ERROR) ctx->error = true;
    else if (evt->event_id == HTTP_EVENT_ON_CONNECTED || evt->event_id == HTTP_EVENT_REDIRECT) {
        ctx->len = 0;
        ctx->buffer[0] = 0;
    }
    return ESP_OK;
}
static void check_reserved(const char *url, ota_check_cb_t cb, void *user_data)
{
    ota_check_result_t result = OTA_CHECK_ERROR_NETWORK;
    manifest_ctx_t *ctx = calloc(1, sizeof(*ctx));
    cJSON *root = NULL;
    if (ctx) {
        esp_http_client_config_t cfg = {
            .url = url, .event_handler = manifest_http_handler, .user_data = ctx,
            .timeout_ms = 15000, .buffer_size = 2048,
        };
        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (client) {
            set_device_id(client);
            esp_err_t err = esp_http_client_perform(client);
            int status = esp_http_client_get_status_code(client);
            esp_http_client_cleanup(client); /* ctx remains alive through cleanup */
            if (ctx->overflow) result = OTA_CHECK_ERROR_PARSE;
            else if (err == ESP_OK && !ctx->error) {
                if (status == 404) result = OTA_CHECK_ERROR_NO_FIRMWARE;
                else if (status == 200) { root = cJSON_ParseWithOpts(ctx->buffer, NULL, true); result = OTA_CHECK_ERROR_PARSE; }
            }
        }
    }
    cJSON *ver = cJSON_GetObjectItemCaseSensitive(root, "version");
    cJSON *fw = cJSON_GetObjectItemCaseSensitive(root, "url");
    cJSON *chg = cJSON_GetObjectItemCaseSensitive(root, "changelog");
    cJSON *date = cJSON_GetObjectItemCaseSensitive(root, "date");
    if (root && cJSON_IsString(ver) && ver->valuestring[0] && strlen(ver->valuestring) < 32 &&
        cJSON_IsString(fw) && valid_url(fw->valuestring) && strlen(fw->valuestring) < sizeof(s_ota_ctx.url) &&
        (!chg || cJSON_IsString(chg)) && (!date || cJSON_IsString(date))) {
        result = version_compare(ver->valuestring, esp_app_get_description()->version) > 0 ?
                 OTA_CHECK_UPDATE_AVAILABLE : OTA_CHECK_UP_TO_DATE;
    }
    /* Callback may reserve an install; no state changes after it returns. */
    atomic_store(&s_ota_ctx.state, OTA_STATE_IDLE);
    cb(result, cJSON_IsString(ver) ? ver->valuestring : NULL,
       cJSON_IsString(chg) ? chg->valuestring : NULL, cJSON_IsString(fw) ? fw->valuestring : NULL,
       cJSON_IsString(date) ? date->valuestring : NULL, user_data);
    cJSON_Delete(root);
    free(ctx);
}
void ota_check(const char *url, ota_check_cb_t cb, void *user_data)
{
    if (!cb) return;
    if (!valid_url(url)) { cb(OTA_CHECK_ERROR_NO_URL, NULL, NULL, NULL, NULL, user_data); return; }
    if (!reserve(OTA_STATE_CHECKING)) { cb(OTA_CHECK_ERROR_BUSY, NULL, NULL, NULL, NULL, user_data); return; }
    check_reserved(url, cb, user_data);
}

static bool candidate_compatible(const esp_partition_t *partition, const esp_app_desc_t *desc)
{
    if (memcmp(desc->project_name, esp_app_get_description()->project_name, sizeof(desc->project_name)) ||
        !memchr(desc->version, 0, sizeof(desc->version)) || strcmp(desc->version, s_ota_ctx.expected_version) ||
        version_compare(desc->version, esp_app_get_description()->version) <= 0 ||
        image_failed(desc->app_elf_sha256)) return false;
    nomadcast_ota_contract_t contract;
    const size_t offset = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t);
    return esp_partition_read(partition, offset, &contract, sizeof(contract)) == ESP_OK &&
        memcmp(&contract, &g_nomadcast_ota_contract, sizeof(contract)) == 0;
}
static bool perform_install(void)
{
    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (!target || target == esp_ota_get_running_partition()) {
        ESP_LOGE(TAG, "No inactive OTA slot");
        return false;
    }
    esp_http_client_config_t http = { .url = s_ota_ctx.url, .timeout_ms = 10000, .buffer_size = 4096 };
    esp_https_ota_config_t cfg = {
        .http_config = &http, .http_client_init_cb = set_device_id, .bulk_flash_erase = false,
    };
    esp_https_ota_handle_t handle = NULL;
    if (esp_https_ota_begin(&cfg, &handle) != ESP_OK) return false;
    esp_app_desc_t desc;
    esp_err_t err = esp_https_ota_get_img_desc(handle, &desc);
    if (err != ESP_OK || !memchr(desc.version, 0, sizeof(desc.version)) ||
        strcmp(desc.version, s_ota_ctx.expected_version) || image_failed(desc.app_elf_sha256)) {
        esp_https_ota_abort(handle);
        return false;
    }
    do {
        if (s_ota_ctx.cancel) { esp_https_ota_abort(handle); return false; }
        err = esp_https_ota_perform(handle);
        int length = esp_https_ota_get_image_size(handle);
        if (length > 0) {
            int pct = (int)(100LL * esp_https_ota_get_image_len_read(handle) / length);
            s_ota_ctx.progress = pct > 99 ? 99 : pct;
        }
        taskYIELD();
    } while (err == ESP_ERR_HTTPS_OTA_IN_PROGRESS);
    if (err != ESP_OK || s_ota_ctx.cancel || !esp_https_ota_is_complete_data_received(handle) ||
        !candidate_compatible(target, &desc)) {
        ESP_LOGE(TAG, "Image incomplete, cancelled, quarantined or incompatible");
        esp_https_ota_abort(handle);
        return false;
    }
    /* finish validates the complete image, then and only then selects it. */
    return esp_https_ota_finish(handle) == ESP_OK;
}
static void install_task(void *arg)
{
    (void)arg;
    bool ok = perform_install();
    s_ota_ctx.progress = ok ? 100 : -2;
    atomic_store(&s_ota_ctx.state, ok ? OTA_STATE_READY_TO_REBOOT : OTA_STATE_FAILED);
    vTaskDelete(NULL);
}
bool ota_start_install(const char *url, const char *version)
{
    if (!valid_url(url) || strlen(url) >= sizeof(s_ota_ctx.url) || !version || !version[0] ||
        strlen(version) >= sizeof(s_ota_ctx.expected_version) || !s_ota_ctx.boot_ready ||
        !s_ota_ctx.resources_ok || !s_ota_ctx.hooks.prepare || !s_ota_ctx.hooks.release) return false;
    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (!target || target == esp_ota_get_running_partition() || !reserve(OTA_STATE_RESERVING))
        return false;
    strcpy(s_ota_ctx.url, url);
    strcpy(s_ota_ctx.expected_version, version);
    s_ota_ctx.progress = -1;
    s_ota_ctx.cancel = false;
    atomic_store(&s_ota_ctx.state, OTA_STATE_PREPARING); /* publish initialized request */
    return true;
}
void ota_process(void)
{
    int64_t now = esp_timer_get_time();
    if (s_ota_ctx.verifying && s_ota_ctx.boot_ready) {
        portENTER_CRITICAL(&s_ota_ctx.boot_lock);
        s_ota_ctx.heartbeat_us = now;
        portEXIT_CRITICAL(&s_ota_ctx.boot_lock);
        if (!s_ota_ctx.resources_ok || !s_ota_ctx.recovery_ok) {
            ESP_LOGE(TAG, "Pending boot failed resource/recovery checks");
            if (esp_ota_mark_app_invalid_rollback_and_reboot() != ESP_OK) esp_restart();
            return;
        }
        if (now - s_ota_ctx.ready_us >= OTA_VERIFY_US) {
            esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
            if (err != ESP_OK) { ESP_LOGE(TAG, "Cannot confirm boot: %s", esp_err_to_name(err)); esp_restart(); return; }
            s_ota_ctx.verifying = false;
            ESP_LOGI(TAG, "Boot accepted after healthy main-loop observation");
        }
    }
    switch (ota_get_state()) {
    case OTA_STATE_PREPARING: {
        if (!s_ota_ctx.prepare_started_us) s_ota_ctx.prepare_started_us = now;
        ota_prepare_result_t result = s_ota_ctx.cancel ? OTA_PREPARE_REJECT : s_ota_ctx.hooks.prepare();
        if (result == OTA_PREPARE_REJECT ||
            esp_timer_get_time() - s_ota_ctx.prepare_started_us > OTA_PREPARE_US) {
            s_ota_ctx.progress = -2;
            s_ota_ctx.state = OTA_STATE_FAILED;
        } else if (result == OTA_PREPARE_READY) {
            s_ota_ctx.state = OTA_STATE_INSTALLING;
            if (xTaskCreate(install_task, "ota_install", 8192, NULL, 5, NULL) != pdPASS) {
                s_ota_ctx.progress = -2;
                s_ota_ctx.state = OTA_STATE_FAILED;
            }
        }
        break;
    }
    case OTA_STATE_READY_TO_REBOOT:
        if (!s_ota_ctx.reboot_started_us) s_ota_ctx.reboot_started_us = now;
        if (now - s_ota_ctx.reboot_started_us >= 1000000) esp_restart();
        break;
    case OTA_STATE_FAILED:
        s_ota_ctx.hooks.release();
        s_ota_ctx.prepare_started_us = s_ota_ctx.reboot_started_us = 0;
        s_ota_ctx.state = OTA_STATE_IDLE;
        break;
    default: break;
    }
}
static void auto_update_cb(ota_check_result_t result, const char *version,
    const char *changelog, const char *url, const char *date, void *arg)
{
    (void)changelog; (void)date; (void)arg;
    if (result == OTA_CHECK_UPDATE_AVAILABLE) ota_start_install(url, version);
}
static void auto_update_task(void *arg)
{
    check_reserved(arg, auto_update_cb, NULL);
    free(arg);
    vTaskDelete(NULL);
}
void ota_auto_update_check(const char *url)
{
    if (!valid_url(url) || !reserve(OTA_STATE_CHECKING)) return;
    char *copy = strdup(url);
    if (!copy || xTaskCreate(auto_update_task, "ota_check", 8192, copy, 5, NULL) != pdPASS) {
        free(copy);
        s_ota_ctx.state = OTA_STATE_IDLE;
    }
}
