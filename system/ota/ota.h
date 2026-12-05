#pragma once
#include <stdbool.h>
#include "server_config.h"
#define OTA_DEFAULT_MANIFEST_URL NOMADCAST_SERVER_BASE "/api/ota/check"
#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    OTA_CHECK_UP_TO_DATE, OTA_CHECK_UPDATE_AVAILABLE, OTA_CHECK_ERROR_NETWORK,
    OTA_CHECK_ERROR_PARSE, OTA_CHECK_ERROR_NO_URL, OTA_CHECK_ERROR_NO_FIRMWARE,
    OTA_CHECK_ERROR_BUSY,
} ota_check_result_t;
typedef void (*ota_check_cb_t)(ota_check_result_t result, const char *version,
    const char *changelog, const char *url, const char *date, void *user_data);
typedef enum {
    OTA_STATE_IDLE, OTA_STATE_CHECKING, OTA_STATE_RESERVING, OTA_STATE_PREPARING,
    OTA_STATE_INSTALLING, OTA_STATE_READY_TO_REBOOT, OTA_STATE_FAILED,
} ota_state_t;
typedef enum { OTA_PREPARE_WAIT, OTA_PREPARE_READY, OTA_PREPARE_REJECT } ota_prepare_result_t;
/* Hooks run ONLY from ota_process() on the main/LVGL owner. prepare is polled
 * for at most 20s. release undoes partial preparation exactly once on failure. */
typedef struct {
    ota_prepare_result_t (*prepare)(void);
    void (*release)(void);
} ota_runtime_hooks_t;

/* After flash_store_init(), before application services. Does NOT confirm the
 * image. Pending boots get a 120s startup and 15s main-loop heartbeat deadline. */
void ota_init(void);
void ota_set_runtime_hooks(const ota_runtime_hooks_t *hooks);
/* After launcher/storage init. Missing SD/network are normal. Pending boots
 * require healthy core UI/resources and 30s of healthy main-loop ticks. */
void ota_boot_ready(bool resources_compatible);
void ota_process(void);
bool ota_boot_verifying(void);
bool ota_is_busy(void);
ota_state_t ota_get_state(void);
int ota_get_progress(void); /* -1 indeterminate, 0..100, -2 failed */
void ota_cancel(void);     /* cooperative; never frees a running worker */
/* Synchronous, callback exactly once after HTTP cleanup in caller's context.
 * Strings are borrowed for the duration of the callback. */
void ota_check(const char *url, ota_check_cb_t cb, void *user_data);
/* Reserves synchronously, copies URL/version. Main-thread preparation precedes
 * worker creation. Service owns cleanup/reboot; callers must not reboot. */
bool ota_start_install(const char *url, const char *expected_version);
void ota_auto_update_check(const char *url);
#ifdef __cplusplus
}
#endif
