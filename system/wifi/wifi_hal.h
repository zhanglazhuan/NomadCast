/*
 * System WiFi service API (ESP-IDF target).
 *
 * The service owns the driver; apps submit operations on the main owner task.
 * On ESP32-S3, system/wifi owns the WiFi driver and its lifecycle.
 */

#ifndef WIFI_HAL_H
#define WIFI_HAL_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── WiFi scan result ───────────────────────────────────────────────────── */
/* Mirrors WifiNetwork in model.h — kept separate so hal is self-contained. */

typedef struct {
    char    ssid[32];
    int     signal_strength;   /* 0–100, mapped from RSSI */
    bool    secured;           /* true if auth != OPEN */
    uint8_t bssid[6];          /* BSSID from scan — for direct connect */
    uint8_t channel;           /* primary channel */
    int8_t  rssi;             /* raw RSSI in dBm (e.g. -45) */
} hal_wifi_ap_t;

/* ── WiFi lifecycle ─────────────────────────────────────────────────────── */

/** Init after NVS. Owns netif/handlers/STA; safe to call multiple times. */
bool hal_wifi_init(void);

/** Stop and deinit WiFi. */
void hal_wifi_deinit(void);

/* ── Current connection ─────────────────────────────────────────────────── */

/** Check if WiFi STA is currently connected to an AP. */
bool hal_wifi_is_connected(void);

/** Get the SSID of the currently connected AP. Returns false if not connected. */
bool hal_wifi_get_current_ssid(char *ssid_out, int size);

/* ── WiFi scan ──────────────────────────────────────────────────────────── */

/**
 * @brief Boot-only blocking scan (~1–3 s). Runtime UI uses scan_start/take.
 * @param out  Receives malloc'd array — caller must free(*out).
 * @return Number of APs found, 0 on failure or no APs.
 */
int hal_wifi_scan(hal_wifi_ap_t **out);

/** Start/poll nonblocking operations on the main owner task. take_scan returns
 *  -1 while pending, otherwise a malloc-owned array/count. */
bool hal_wifi_scan_start(void);
int hal_wifi_scan_take(hal_wifi_ap_t **out);
bool hal_wifi_connect_start(const char *ssid, const char *password,
                            const uint8_t *bssid, uint8_t channel);
void hal_wifi_process(void);
void hal_wifi_cancel_operation(void);

/* ── WiFi connect ───────────────────────────────────────────────────────── */

/**
 * @brief Boot-only adapter: blocks until success, failure, or ~15 s timeout.
 * After return, result is available via hal_wifi_get_connect_result().
 */
void hal_wifi_connect(const char *ssid, const char *password);

/**
 * @brief Connect with explicit BSSID + channel from a previous scan.
 * Avoids the driver's internal scan-cache lookup which can race after
 * a fresh scan and cause "Haven't to connect to a suitable AP now!".
 */
void hal_wifi_connect_bssid(const char *ssid, const char *password,
                             const uint8_t bssid[6], uint8_t channel);

/**
 * @brief Inspect the last completed connect result (retained until next request).
 * @return true if a result is available, false if nothing pending.
 */
bool hal_wifi_get_connect_result(bool *out_success, const char **out_error);

/** Get raw WiFi disconnect reason code (e.g. 15=4WAY_HANDSHAKE, 202=AUTH_FAIL) */
int  hal_wifi_get_disconnect_reason(void);

#ifdef __cplusplus
}
#endif

#endif /* WIFI_HAL_H */
