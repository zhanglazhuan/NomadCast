#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "model.h"
#include "hal.h"
#include "wifi_cred.h"
#include "esp_log.h"

static const char *TAG = "settings";
#include "app.h"
#include "flash_store.h"
#include "sleep_monitor.h"
#include "clock.h"
#include "lang.h"

/* The scan result (hal_wifi_ap_t[]) is cast straight to WifiNetwork* below.
 * Guard the assumption at compile time — a size mismatch silently garbles the
 * SSID of every network after the first (wrong indexing stride). */
_Static_assert(sizeof(WifiNetwork) == sizeof(hal_wifi_ap_t),
               "WifiNetwork and hal_wifi_ap_t must have identical layout");

/* ── Predefined options ────────────────────────────────────────────────────────────── */

const char* settings_language_labels[] = {"简体中文", "English"};
const char* settings_language_options = "简体中文\nEnglish";

/* ── Lifecycle ──────────────────────────────────────────────────────────────── */

void settings_model_init(struct SettingsApp* app) {
    app->model = (SettingsModel*)malloc(sizeof(SettingsModel));
    if (!app->model) {
        ESP_LOGE(TAG, "model memory allocation failed");
        return;
    }
    memset(app->model, 0, sizeof(SettingsModel));

    // Defaults (overridden by NVS if saved values exist)
    flash_get_str("settings", "tz", app->model->timezone_tz,
                  sizeof(app->model->timezone_tz), "CST-8");
    app->model->language_idx = flash_get_i32("settings", "lang", CONFIG_NOMADCAST_DEFAULT_LANGUAGE);
    lang_set((lang_t)app->model->language_idx);   /* sync global (covers pc_demo without lang_init) */
    app->model->time_format_24h = flash_get_bool("settings", "fmt24", true);
    app->model->sleep_timeout_min = flash_get_i32("settings", "sleep", 5);
    app->model->auto_power_off_min = flash_get_i32("settings", "auto_power_off", 15);
    app->model->icon_size_idx = flash_get_i32("settings", "icon_size", 0);
    app->model->wifi_enabled = flash_get_bool("settings", "wifi", true);
    /* Restore WiFi state from hardware (survives app exit/re-enter) */
    app->model->connected_ssid[0] = '\0';
    app->model->scanned_networks = NULL;
    app->model->scanned_count = 0;
    app->model->wifi_scanning = false;
    app->model->wifi_scan_autoconnect = false;
    app->model->auto_update = flash_get_bool("settings", "autoup", false);
    app->model->update_checking = false;

    /* Sync sleep monitor with loaded timeouts */
    sleep_monitor_set_timeout(app->model->sleep_timeout_min);
    sleep_monitor_set_auto_power_off_timeout(app->model->auto_power_off_min);

    /* Sync clock with loaded settings */
    clock_set_timezone(app->model->timezone_tz);
    clock_set_format_24h(app->model->time_format_24h);

    /* Restore WiFi state from hardware (survives app exit/re-enter) */
    if (app->model->wifi_enabled) {
        hal_wifi_init();  /* idempotent — no-op if already running */

        /* Restore connected SSID from live hardware state */
        char cur_ssid[32];
        if (hal_wifi_get_current_ssid(cur_ssid, sizeof(cur_ssid))) {
            strncpy(app->model->connected_ssid, cur_ssid,
                    sizeof(app->model->connected_ssid) - 1);
            ESP_LOGI(TAG, "Restored connected SSID: '%s'", cur_ssid);
        }

        app->model->wifi_scanning = true;
        app->model->wifi_scan_autoconnect = false;
    }

    ESP_LOGI(TAG, "init done");
}

void settings_model_deinit(struct SettingsApp* app) {
    if (app->model) {
        if (app->model->wifi_scan_started || app->model->wifi_connecting)
            hal_wifi_cancel_operation();
        memset(app->model->pending_password, 0, sizeof(app->model->pending_password));
        if (app->model->scanned_networks) free(app->model->scanned_networks);
        free(app->model);
        app->model = NULL;
    }
    ESP_LOGI(TAG, "deinit done");
}

/* ── General ───────────────────────────────────────────────────────────────── */

const char* settings_model_get_timezone(struct SettingsApp* app) {
    return app->model ? app->model->timezone_tz : "CST-8";
}
void settings_model_set_timezone(struct SettingsApp* app, const char *tz) {
    if (!app->model || !tz) return;
    strncpy(app->model->timezone_tz, tz, sizeof(app->model->timezone_tz) - 1);
    app->model->timezone_tz[sizeof(app->model->timezone_tz) - 1] = '\0';
    flash_set_str("settings", "tz", app->model->timezone_tz);
    clock_set_timezone(app->model->timezone_tz);
    ESP_LOGI(TAG, "timezone set to %s", app->model->timezone_tz);
}

int settings_model_get_language(struct SettingsApp* app) {
    (void)app;
    return (int)lang_get();
}
void settings_model_set_language(struct SettingsApp* app, int idx) {
    if (!app->model) return;
    app->model->language_idx = idx;
    flash_set_i32("settings", "lang", idx);
    lang_set((lang_t)idx);
    ESP_LOGI(TAG, "language set to %d",idx);
}

bool settings_model_get_time_format_24h(struct SettingsApp* app) {
    return app->model ? app->model->time_format_24h : true;
}
void settings_model_set_time_format_24h(struct SettingsApp* app, bool fmt24) {
    if (!app->model) return;
    app->model->time_format_24h = fmt24;
    flash_set_bool("settings", "fmt24", fmt24);
    clock_set_format_24h(fmt24);
    ESP_LOGI(TAG, "time format 24h=%d",fmt24);
}

int settings_model_get_sleep_timeout(struct SettingsApp* app) {
    return app->model ? app->model->sleep_timeout_min : 5;
}
void settings_model_set_sleep_timeout(struct SettingsApp* app, int minutes) {
    if (!app->model) return;
    app->model->sleep_timeout_min = minutes;
    flash_set_i32("settings", "sleep", minutes);
    sleep_monitor_set_timeout(minutes);
    ESP_LOGI(TAG, "sleep timeout set to %d min",minutes);
}

int settings_model_get_auto_power_off(struct SettingsApp* app) {
    return app->model ? app->model->auto_power_off_min : 15;
}
void settings_model_set_auto_power_off(struct SettingsApp* app, int minutes) {
    if (!app->model) return;
    app->model->auto_power_off_min = minutes;
    flash_set_i32("settings", "auto_power_off", minutes);
    sleep_monitor_set_auto_power_off_timeout(minutes);
    ESP_LOGI(TAG, "auto power-off set to %d min", minutes);
}

int settings_model_get_icon_size(struct SettingsApp* app) {
    return app->model ? app->model->icon_size_idx : 0;
}
void settings_model_set_icon_size(struct SettingsApp* app, int idx) {
    if (!app->model) return;
    app->model->icon_size_idx = idx;
    flash_set_i32("settings", "icon_size", idx);
    ESP_LOGI(TAG, "icon size set to %d", idx);
}

/* ── WIFI ──────────────────────────────────────────────────────────────────── */

bool settings_model_get_wifi_enabled(struct SettingsApp* app) {
    return app->model ? app->model->wifi_enabled : false;
}
void settings_model_set_wifi_enabled(struct SettingsApp* app, bool enabled) {
    if (!app->model) return;
    SettingsModel *m = app->model;
    m->wifi_enabled = enabled;
    flash_set_bool("settings", "wifi", enabled);
    m->wifi_connecting = false; m->wifi_scan_started = false;
    m->wifi_scanning = false; m->pending_connect = false;
    memset(m->pending_password, 0, sizeof(m->pending_password));
    if (enabled) {
        if (!hal_wifi_init()) { ESP_LOGE(TAG, "WiFi init failed"); m->wifi_enabled = false; return; }
        m->wifi_scanning = true; m->wifi_scan_autoconnect = true;
        m->wifi_next_credential = 0;
    } else {
        m->connected_ssid[0] = '\0';
        free(m->scanned_networks); m->scanned_networks = NULL; m->scanned_count = 0;
        hal_wifi_deinit();
    }
}

void settings_model_do_scan_and_connect(struct SettingsApp *app) {
    settings_model_request_wifi_scan(app);
    if (app->model) { app->model->wifi_scan_autoconnect = true; app->model->wifi_next_credential = 0; }
}

bool settings_model_connect(struct SettingsApp *app, const char *ssid, const char *password,
                            const uint8_t *bssid, uint8_t channel) {
    SettingsModel *m = app->model;
    if (!m || !m->wifi_enabled || m->wifi_connecting || m->wifi_scan_started) return false;
    if (!hal_wifi_connect_start(ssid, password, bssid, channel)) return false;
    snprintf(m->pending_ssid, sizeof(m->pending_ssid), "%s", ssid);
    snprintf(m->pending_password, sizeof(m->pending_password), "%s", password);
    m->pending_connect = false;
    m->wifi_connecting = true;
    return true;
}

bool settings_model_process(struct SettingsApp *app) {
    SettingsModel *m = app->model;
    if (!m || !m->wifi_enabled || app->stopping) return false;
    bool changed = false;
    if (m->wifi_scanning && !m->wifi_scan_started && !m->wifi_connecting) {
        if (hal_wifi_scan_start()) m->wifi_scan_started = true;
        else { m->wifi_scanning = false; changed = true; }
    }
    if (m->wifi_scan_started) {
        hal_wifi_ap_t *networks = NULL;
        int count = hal_wifi_scan_take(&networks);
        if (count >= 0) {
            free(m->scanned_networks);
            m->scanned_networks = (WifiNetwork *)networks; m->scanned_count = count;
            m->wifi_scan_started = false; m->wifi_scanning = false;
            changed = true;
        }
    }
    if (m->wifi_connecting) {
        bool connected; const char *error;
        if (hal_wifi_get_connect_result(&connected, &error)) {
            m->wifi_connecting = false;
            m->pending_connect = true;
            if (connected) {
                snprintf(m->connected_ssid, sizeof(m->connected_ssid), "%s", m->pending_ssid);
                wifi_cred_save(m->pending_ssid, m->pending_password);
                m->wifi_scan_autoconnect = false;
            } else ESP_LOGW(TAG, "connection failed: %s", error ? error : "unknown");
            memset(m->pending_password, 0, sizeof(m->pending_password));
            changed = true;
        }
    }
    if (m->wifi_scan_autoconnect && !m->wifi_scanning && !m->wifi_connecting) {
        wifi_cred_t credentials[MAX_WIFI_CREDS];
        int count = wifi_cred_load_all(credentials, MAX_WIFI_CREDS);
        while (m->wifi_next_credential < count) {
            wifi_cred_t *cred = &credentials[m->wifi_next_credential++];
            bool submitted = false;
            for (int i = 0; i < m->scanned_count; ++i) {
                WifiNetwork *net = &m->scanned_networks[i];
                if (strcmp(net->ssid, cred->ssid) == 0) {
                    submitted = settings_model_connect(app, cred->ssid, cred->password, net->bssid, net->channel);
                    break;
                }
            }
            if (submitted) break;
        }
        memset(credentials, 0, sizeof(credentials));
        if (!m->wifi_connecting) m->wifi_scan_autoconnect = false;
    }
    return changed;
}

const char* settings_model_get_connected_ssid(struct SettingsApp* app) {
    if (!app->model || !app->model->wifi_enabled) return NULL;
    return app->model->connected_ssid[0] ? app->model->connected_ssid : NULL;
}

int settings_model_get_scanned_count(struct SettingsApp* app) {
    return app->model ? app->model->scanned_count : 0;
}

const WifiNetwork* settings_model_get_scanned_networks(struct SettingsApp* app) {
    return app->model ? app->model->scanned_networks : NULL;
}

void settings_model_request_wifi_scan(struct SettingsApp* app) {
    if (!app->model || !app->model->wifi_enabled || app->model->wifi_connecting ||
        app->model->wifi_scan_started) return;
    app->model->wifi_scanning = true;
    app->model->wifi_scan_autoconnect = false;
}
void settings_model_start_wifi_scan(struct SettingsApp* app) { settings_model_request_wifi_scan(app); }

void settings_model_set_pending_connect(struct SettingsApp* app, const char* ssid) {
    if (!app->model) return;
    app->model->pending_connect = true;
    strncpy(app->model->pending_ssid, ssid, sizeof(app->model->pending_ssid) - 1);
    app->model->pending_ssid[sizeof(app->model->pending_ssid) - 1] = '\0';
}

bool settings_model_auto_connect(struct SettingsApp* app, const char *ssid) {
    char password[64];
    if (!wifi_cred_find(ssid, password, sizeof(password))) return false;
    bool submitted = settings_model_connect(app, ssid, password, NULL, 0);
    memset(password, 0, sizeof(password));
    return submitted;
}

bool settings_model_get_and_clear_pending_connect(struct SettingsApp* app, char* ssid_out, int ssid_size) {
    if (!app->model || !app->model->pending_connect) return false;
    if (ssid_out) strncpy(ssid_out, app->model->pending_ssid, ssid_size - 1);
    app->model->pending_connect = false;
    return true;
}

/* ── Storage ───────────────────────────────────────────────────────────────── */

#include "usb_storage.h"
#include "ff.h"  /* FatFS f_getfree */

int settings_model_get_storage_used_mb(struct SettingsApp* app) {
    (void)app;
    if (!usb_storage_local_available()) return -1;
    FATFS *fs = NULL;
    DWORD free_clst = 0;
    /* FatFS drive "0:" = first mounted volume (SD card at /sdcard) */
    FRESULT res = f_getfree("0:/", &free_clst, &fs);
    if (res != FR_OK || !fs) return -1;
    DWORD total_sectors = (fs->n_fatent - 2) * fs->csize;
    DWORD used_sectors  = total_sectors - free_clst * fs->csize;
    uint64_t used_bytes  = (uint64_t)used_sectors  * fs->ssize;
    return (int)(used_bytes / (1024 * 1024));
}

int settings_model_get_storage_total_mb(struct SettingsApp* app) {
    (void)app;
    if (!usb_storage_local_available()) return -1;
    FATFS *fs = NULL;
    DWORD free_clst = 0;
    FRESULT res = f_getfree("0:/", &free_clst, &fs);
    if (res != FR_OK || !fs) return -1;
    uint64_t total_bytes = (uint64_t)(fs->n_fatent - 2) * fs->csize * fs->ssize;
    return (int)(total_bytes / (1024 * 1024));
}

void settings_model_clean_storage(struct SettingsApp* app) {
    (void)app;
    /* TODO: implement actual cleanup (delete .nomadcast/downloads/ etc.) */
    ESP_LOGI(TAG, "storage clean requested (not yet implemented)");
}

/* ── Update ─────────────────────────────────────────────────────────────────── */

bool settings_model_get_auto_update(struct SettingsApp* app) {
    return app->model ? app->model->auto_update : false;
}
void settings_model_set_auto_update(struct SettingsApp* app, bool enabled) {
    if (!app->model) return;
    app->model->auto_update = enabled;
    flash_set_bool("settings", "autoup", enabled);
    ESP_LOGI(TAG, "auto update set to %d",enabled);
}
void settings_model_check_update(struct SettingsApp* app) {
    if (!app->model) return;
    app->model->update_checking = true;
    ESP_LOGI(TAG, "checking for update...");
    // Mock: set to false automatically after 1 second (simulated with a timer in the view layer)
}
