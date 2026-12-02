/** WiFi owner service. ESP events signal completion; UI code never waits for scan/connect. */
#include "wifi_hal.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "app_event.h"

#define CONNECTED_BIT BIT0
#define DISCONNECTED_BIT BIT1
#define SCAN_DONE_BIT BIT2
#define OP_TIMEOUT_US 20000000LL
#define MAX_SCAN_APS 64

typedef enum { WIFI_IDLE, WIFI_SCAN, WIFI_RESETTING, WIFI_CONNECTING } wifi_operation_t;
typedef struct {
    bool initialized;
    _Atomic bool ready;
    _Atomic unsigned reason;
    esp_netif_t *netif;
    EventGroupHandle_t events;
    esp_event_handler_instance_t wifi_handler, ip_handler;
    wifi_operation_t operation;
    wifi_config_t target;
    int64_t deadline;
    bool scan_ready;
    int result; /* 0 pending/none, 1 success, -1 failure */
    char error[80];
} wifi_hal_ctx_t;
static wifi_hal_ctx_t s_wifi_hal_ctx;
static const char *TAG = "wifi_hal";

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *event = data;
        s_wifi_hal_ctx.reason = event->reason;
        s_wifi_hal_ctx.ready = false;
        xEventGroupSetBits(s_wifi_hal_ctx.events, DISCONNECTED_BIT);
        app_event_fire(APP_EVENT_WIFI_DISCONNECTED, NULL);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        xEventGroupSetBits(s_wifi_hal_ctx.events, SCAN_DONE_BIT);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        s_wifi_hal_ctx.ready = true;
        s_wifi_hal_ctx.reason = 0;
        /* Streaming requires modem sleep disabled after association. */
        esp_err_t err = esp_wifi_set_ps(WIFI_PS_NONE);
        if (err != ESP_OK) ESP_LOGW(TAG, "power-save policy: %s", esp_err_to_name(err));
        if (s_wifi_hal_ctx.netif) {
            esp_netif_dns_info_t main_dns;
            bool has_main = esp_netif_get_dns_info(s_wifi_hal_ctx.netif, ESP_NETIF_DNS_MAIN, &main_dns) == ESP_OK &&
                main_dns.ip.type == ESP_IPADDR_TYPE_V4 && main_dns.ip.u_addr.ip4.addr != 0;
            esp_netif_dns_info_t dns = { .ip = ESP_IP4ADDR_INIT(223, 5, 5, 5) };
            esp_netif_set_dns_info(s_wifi_hal_ctx.netif, has_main ? ESP_NETIF_DNS_BACKUP : ESP_NETIF_DNS_MAIN, &dns);
        }
        xEventGroupSetBits(s_wifi_hal_ctx.events, CONNECTED_BIT);
        app_event_fire(APP_EVENT_WIFI_CONNECTED, NULL);
    }
}

bool hal_wifi_init(void)
{
    if (s_wifi_hal_ctx.initialized) return true;
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return false;
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return false;
    s_wifi_hal_ctx.events = xEventGroupCreate();
    if (!s_wifi_hal_ctx.events) return false;
    s_wifi_hal_ctx.netif = esp_netif_create_default_wifi_sta();
    if (!s_wifi_hal_ctx.netif) goto fail_group;
    wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&config);
    if (err != ESP_OK) goto fail_netif;
    err = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL, &s_wifi_hal_ctx.wifi_handler);
    if (err != ESP_OK) goto fail_driver;
    err = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi_event, NULL, &s_wifi_hal_ctx.ip_handler);
    if (err != ESP_OK) goto fail_wifi_handler;
    err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err == ESP_OK) err = esp_wifi_start();
    if (err != ESP_OK) goto fail_ip_handler;
    s_wifi_hal_ctx.initialized = true;
    s_wifi_hal_ctx.operation = WIFI_IDLE;
    esp_wifi_set_ps(WIFI_PS_NONE);
    esp_log_level_set("wifi", ESP_LOG_WARN);
    return true;
fail_ip_handler:
    esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, s_wifi_hal_ctx.ip_handler);
fail_wifi_handler:
    esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, s_wifi_hal_ctx.wifi_handler);
fail_driver:
    esp_wifi_deinit();
fail_netif:
    esp_netif_destroy_default_wifi(s_wifi_hal_ctx.netif); s_wifi_hal_ctx.netif = NULL;
fail_group:
    vEventGroupDelete(s_wifi_hal_ctx.events); s_wifi_hal_ctx.events = NULL;
    ESP_LOGE(TAG, "initialization failed: %s", esp_err_to_name(err));
    return false;
}

void hal_wifi_cancel_operation(void)
{
    if (!s_wifi_hal_ctx.initialized) return;
    wifi_operation_t op = s_wifi_hal_ctx.operation;
    s_wifi_hal_ctx.operation = WIFI_IDLE;
    s_wifi_hal_ctx.result = 0;
    s_wifi_hal_ctx.scan_ready = false;
    if (op == WIFI_SCAN) esp_wifi_scan_stop();
    if (op == WIFI_CONNECTING || op == WIFI_RESETTING) esp_wifi_disconnect();
    xEventGroupClearBits(s_wifi_hal_ctx.events, CONNECTED_BIT | DISCONNECTED_BIT | SCAN_DONE_BIT);
}

void hal_wifi_deinit(void)
{
    if (!s_wifi_hal_ctx.initialized) return;
    /* Unregister while the event group/netif are still alive. The event-loop
     * mutex also waits for an executing callback before unlinking its instance. */
    esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, s_wifi_hal_ctx.wifi_handler);
    esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, s_wifi_hal_ctx.ip_handler);
    esp_wifi_stop();
    esp_wifi_deinit();
    esp_netif_destroy_default_wifi(s_wifi_hal_ctx.netif);
    vEventGroupDelete(s_wifi_hal_ctx.events);
    s_wifi_hal_ctx.netif = NULL; s_wifi_hal_ctx.events = NULL;
    s_wifi_hal_ctx.ready = false; s_wifi_hal_ctx.initialized = false;
    s_wifi_hal_ctx.operation = WIFI_IDLE; s_wifi_hal_ctx.scan_ready = false; s_wifi_hal_ctx.result = 0;
    app_event_fire(APP_EVENT_WIFI_DISCONNECTED, NULL);
}

bool hal_wifi_is_connected(void) { return s_wifi_hal_ctx.ready; }
bool hal_wifi_get_current_ssid(char *out, int size)
{
    if (!s_wifi_hal_ctx.initialized || !out || size < 1 || !s_wifi_hal_ctx.ready) return false;
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) return false;
    snprintf(out, size, "%.*s", (int)sizeof(ap.ssid), (char *)ap.ssid);
    return true;
}

static void connect_failed(esp_err_t err)
{
    s_wifi_hal_ctx.operation = WIFI_IDLE;
    s_wifi_hal_ctx.result = -1;
    snprintf(s_wifi_hal_ctx.error, sizeof(s_wifi_hal_ctx.error), "Connection failed (%s, reason %u)",
             esp_err_to_name(err), (unsigned)s_wifi_hal_ctx.reason);
}
static void start_target(void)
{
    xEventGroupClearBits(s_wifi_hal_ctx.events, CONNECTED_BIT | DISCONNECTED_BIT);
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &s_wifi_hal_ctx.target);
    if (err == ESP_OK) err = esp_wifi_connect();
    if (err != ESP_OK) { connect_failed(err); return; }
    s_wifi_hal_ctx.operation = WIFI_CONNECTING;
    s_wifi_hal_ctx.deadline = esp_timer_get_time() + OP_TIMEOUT_US;
}

void hal_wifi_process(void)
{
    if (!s_wifi_hal_ctx.initialized) return;
    EventBits_t bits = xEventGroupWaitBits(s_wifi_hal_ctx.events,
        CONNECTED_BIT | DISCONNECTED_BIT | SCAN_DONE_BIT, pdTRUE, pdFALSE, 0);
    int64_t now = esp_timer_get_time();
    if (s_wifi_hal_ctx.operation == WIFI_RESETTING) {
        if ((bits & DISCONNECTED_BIT) || now >= s_wifi_hal_ctx.deadline) start_target();
    } else if (s_wifi_hal_ctx.operation == WIFI_CONNECTING) {
        if (bits & CONNECTED_BIT) { s_wifi_hal_ctx.operation = WIFI_IDLE; s_wifi_hal_ctx.result = 1; }
        else if ((bits & DISCONNECTED_BIT) || now >= s_wifi_hal_ctx.deadline) {
            connect_failed(now >= s_wifi_hal_ctx.deadline ? ESP_ERR_TIMEOUT : ESP_FAIL);
            esp_wifi_disconnect();
        }
    } else if (s_wifi_hal_ctx.operation == WIFI_SCAN) {
        if ((bits & SCAN_DONE_BIT) || now >= s_wifi_hal_ctx.deadline) {
            if (!(bits & SCAN_DONE_BIT)) esp_wifi_scan_stop();
            s_wifi_hal_ctx.operation = WIFI_IDLE;
            s_wifi_hal_ctx.scan_ready = true;
        }
    }
}

bool hal_wifi_scan_start(void)
{
    if (!s_wifi_hal_ctx.initialized || s_wifi_hal_ctx.operation != WIFI_IDLE) return false;
    s_wifi_hal_ctx.scan_ready = false;
    xEventGroupClearBits(s_wifi_hal_ctx.events, SCAN_DONE_BIT);
    wifi_scan_config_t config = { .show_hidden = false };
    esp_err_t err = esp_wifi_scan_start(&config, false);
    if (err != ESP_OK) { ESP_LOGW(TAG, "scan: %s", esp_err_to_name(err)); return false; }
    s_wifi_hal_ctx.operation = WIFI_SCAN;
    s_wifi_hal_ctx.deadline = esp_timer_get_time() + OP_TIMEOUT_US;
    return true;
}

int hal_wifi_scan_take(hal_wifi_ap_t **out)
{
    if (!out) return 0;
    *out = NULL;
    if (!s_wifi_hal_ctx.scan_ready) return -1;
    s_wifi_hal_ctx.scan_ready = false;
    uint16_t count = 0;
    if (esp_wifi_scan_get_ap_num(&count) != ESP_OK || count == 0) {
        esp_wifi_clear_ap_list(); return 0;
    }
    if (count > MAX_SCAN_APS) count = MAX_SCAN_APS;
    wifi_ap_record_t *records = calloc(count, sizeof(*records));
    hal_wifi_ap_t *networks = calloc(count, sizeof(*networks));
    if (!records || !networks || esp_wifi_scan_get_ap_records(&count, records) != ESP_OK) {
        free(records); free(networks); esp_wifi_clear_ap_list(); return 0;
    }
    for (int i = 0; i < count; ++i) {
        snprintf(networks[i].ssid, sizeof(networks[i].ssid), "%.*s", (int)sizeof(networks[i].ssid) - 1, (char *)records[i].ssid);
        int rssi = records[i].rssi;
        networks[i].signal_strength = rssi <= -100 ? 0 : rssi >= -20 ? 100 : (rssi + 100) * 100 / 80;
        networks[i].secured = records[i].authmode != WIFI_AUTH_OPEN;
        memcpy(networks[i].bssid, records[i].bssid, 6);
        networks[i].channel = records[i].primary;
        networks[i].rssi = records[i].rssi;
    }
    free(records);
    *out = networks;
    return count;
}

bool hal_wifi_connect_start(const char *ssid, const char *password, const uint8_t *bssid, uint8_t channel)
{
    if (!s_wifi_hal_ctx.initialized || s_wifi_hal_ctx.operation != WIFI_IDLE || !ssid || !password) return false;
    memset(&s_wifi_hal_ctx.target, 0, sizeof(s_wifi_hal_ctx.target));
    snprintf((char *)s_wifi_hal_ctx.target.sta.ssid, sizeof(s_wifi_hal_ctx.target.sta.ssid), "%s", ssid);
    snprintf((char *)s_wifi_hal_ctx.target.sta.password, sizeof(s_wifi_hal_ctx.target.sta.password), "%s", password);
    s_wifi_hal_ctx.target.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    s_wifi_hal_ctx.target.sta.failure_retry_cnt = 5;
    if (bssid) { s_wifi_hal_ctx.target.sta.bssid_set = true; memcpy(s_wifi_hal_ctx.target.sta.bssid, bssid, 6); s_wifi_hal_ctx.target.sta.channel = channel; }
    s_wifi_hal_ctx.result = 0; s_wifi_hal_ctx.reason = 0;
    xEventGroupClearBits(s_wifi_hal_ctx.events, CONNECTED_BIT | DISCONNECTED_BIT);
    esp_err_t err = esp_wifi_disconnect();
    if (err == ESP_OK) {
        s_wifi_hal_ctx.operation = WIFI_RESETTING;
        s_wifi_hal_ctx.deadline = esp_timer_get_time() + 1000000;
    } else start_target();
    return true;
}

/* Blocking adapters are retained for boot/standalone callers, never used by UI. */
int hal_wifi_scan(hal_wifi_ap_t **out)
{
    *out = NULL;
    if (!hal_wifi_scan_start()) return 0;
    int count;
    do { hal_wifi_process(); count = hal_wifi_scan_take(out); if (count < 0) vTaskDelay(1); } while (count < 0);
    return count;
}
void hal_wifi_connect_bssid(const char *ssid, const char *password, const uint8_t bssid[6], uint8_t channel)
{
    if (!hal_wifi_connect_start(ssid, password, bssid, channel)) { connect_failed(ESP_ERR_INVALID_STATE); return; }
    while (s_wifi_hal_ctx.operation == WIFI_RESETTING || s_wifi_hal_ctx.operation == WIFI_CONNECTING) { hal_wifi_process(); vTaskDelay(1); }
}
void hal_wifi_connect(const char *ssid, const char *password) { hal_wifi_connect_bssid(ssid, password, NULL, 0); }
bool hal_wifi_get_connect_result(bool *success, const char **error)
{
    if (!s_wifi_hal_ctx.result) return false;
    if (success) *success = s_wifi_hal_ctx.result > 0;
    if (error) *error = s_wifi_hal_ctx.result > 0 ? NULL : s_wifi_hal_ctx.error;
    return true;
}
int hal_wifi_get_disconnect_reason(void) { return (int)s_wifi_hal_ctx.reason; }
