/*
 * NomadCast — sys/battery: periodic battery monitor.
 *
 * Every 10 s: read voltage (ADC1_CH2 / GPIO3, x2 divider), quantize to percent
 * via a Li-ion OCV table, read charging (CHAG / GPIO8 low). When the status-bar
 * icon bucket or charging state changes, fire APP_EVENT_BATTERY_CHANGED.
 * Publish LOW/CRITICAL independently of icon buckets for power protection.
 * ADC logic ported from debug/t_battery.
 */
#include "battery.h"
#include "app_event.h"
#include "lvgl.h"
#include "driver/gpio.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_log.h"
#include "esp_err.h"
#include "nomadcast.h"

static const char *TAG = "battery";

#define PIN_CHAG        NOMADCAST_BAT_CHG_PIN
#define BAT_ADC_UNIT    NOMADCAST_BAT_ADC_UNIT
#define BAT_ADC_CHANNEL NOMADCAST_BAT_ADC_CHANNEL   /* GPIO3 on PCB V1.2 */
#define BAT_DIVIDER     NOMADCAST_BAT_DIVIDER
#define BAT_SAMPLES     16
#define BAT_PERIOD_MS   10000

typedef enum {
    BATTERY_LEVEL_NORMAL,
    BATTERY_LEVEL_LOW,
    BATTERY_LEVEL_CRITICAL,
} battery_level_t;

typedef struct {
    adc_oneshot_unit_handle_t adc;
    adc_cali_handle_t cali;
    lv_timer_t *timer;
    int last_bucket;
    int last_percent;
    int last_mv;
    bool last_charging;
    bool sample_valid;
    battery_level_t level;
} battery_ctx_t;

static battery_ctx_t s_battery_ctx = {
    .last_bucket = -1, /* First sample always fires. */
    .last_percent = -1,
};

/* Li-ion open-circuit voltage (real mV after x2 divider) → percent. */
static int battery_percent_from_mv(int mv)
{
    static const struct { int mv; int pct; } TBL[] = {
        {4200, 100}, {4000, 85}, {3900, 75}, {3800, 60},
        {3700, 40},  {3600, 20}, {3500, 10}, {3300, 0},
    };
    const int N = (int)(sizeof(TBL) / sizeof(TBL[0]));
    if (mv >= TBL[0].mv)     return 100;
    if (mv <= TBL[N - 1].mv) return 0;
    for (int i = 0; i < N - 1; i++) {
        if (mv <= TBL[i].mv && mv >= TBL[i + 1].mv) {
            int dv = TBL[i].mv  - TBL[i + 1].mv;
            int dp = TBL[i].pct - TBL[i + 1].pct;
            return TBL[i + 1].pct + (mv - TBL[i + 1].mv) * dp / dv;
        }
    }
    return 0;
}

/* Mirror lv_status_bar get_battery_icon() thresholds so the event fires exactly
 * when the displayed icon would change. */
static int battery_bucket(int pct)
{
    if (pct >= 100) return 7;
    if (pct >= 86)  return 6;
    if (pct >= 72)  return 5;
    if (pct >= 58)  return 4;
    if (pct >= 43)  return 3;
    if (pct >= 29)  return 2;
    if (pct >= 15)  return 1;
    return 0;
}

/* Averaged real battery voltage in millivolts (after x2 divider). 0 on failure. */
static int battery_voltage_mv(void)
{
    long sum = 0;
    int got = 0;
    for (int i = 0; i < BAT_SAMPLES; i++) {
        int raw, mv;
        if (adc_oneshot_read(s_battery_ctx.adc, BAT_ADC_CHANNEL, &raw) != ESP_OK) continue;
        if (adc_cali_raw_to_voltage(s_battery_ctx.cali, raw, &mv) != ESP_OK) continue;
        sum += mv;
        got++;
    }
    if (got < BAT_SAMPLES / 2) return 0;
    return (int)(sum / got) * BAT_DIVIDER;
}

static bool battery_read(void)
{
    int mv = battery_voltage_mv();
    /* Confirm a critical reading with an independent averaged sample. A read
     * failure must not shut down the device or overwrite the last good value. */
    if (mv > 0 && battery_percent_from_mv(mv) < 5) {
        int confirm = battery_voltage_mv();
        if (confirm <= 0) mv = 0;
        else if (confirm > mv) mv = confirm;
    }
    s_battery_ctx.sample_valid = mv > 0;
    if (!s_battery_ctx.sample_valid) {
        ESP_LOGW(TAG, "Battery sample failed; retaining last valid reading");
        return false;
    }
    s_battery_ctx.last_mv = mv;
    s_battery_ctx.last_percent = battery_percent_from_mv(mv);
    s_battery_ctx.last_charging = gpio_get_level(PIN_CHAG) == 0;
    return true;
}

static void battery_notify_level(int pct, bool charging)
{
    /* Critical protection is latched until reboot. Low-voltage recovery while
     * saving must not revoke an already-published mandatory shutdown. */
    if (s_battery_ctx.level == BATTERY_LEVEL_CRITICAL) return;
    if (pct >= 18) {
        s_battery_ctx.level = BATTERY_LEVEL_NORMAL;
        return;
    }
    battery_level_t next;
    app_event_t event;
    if (pct < 5) {
        next = BATTERY_LEVEL_CRITICAL;
        event = APP_EVENT_BATTERY_CRITICAL;
    } else if (pct < 15 && s_battery_ctx.level == BATTERY_LEVEL_NORMAL) {
        next = BATTERY_LEVEL_LOW;
        event = APP_EVENT_BATTERY_LOW;
    } else return;

    app_event_battery_t data = { .percent = pct, .charging = charging };
    /* Keep the transition unacknowledged on failure so the next valid sample
     * retries it. The event bus retains protection events outside the key FIFO. */
    if (app_event_fire(event, &data)) s_battery_ctx.level = next;
    else ESP_LOGW(TAG, "Could not publish battery protection event; will retry");
}

static void battery_sample(void)
{
    bool was_charging = s_battery_ctx.last_charging;
    if (!battery_read()) return;
    int  pct      = s_battery_ctx.last_percent;
    bool charging = s_battery_ctx.last_charging;
    int  bucket   = battery_bucket(pct);

    bool changed = (bucket != s_battery_ctx.last_bucket) || (charging != was_charging);

    s_battery_ctx.last_bucket   = bucket;

    if (changed) {
        app_event_battery_t data = { .percent = pct, .charging = charging };
        app_event_fire(APP_EVENT_BATTERY_CHANGED, &data);
        ESP_LOGI(TAG, "%d%% charging=%d (mv=%d) -> event", pct, charging, s_battery_ctx.last_mv);
    }
    battery_notify_level(pct, charging);
}

static void battery_timer_cb(lv_timer_t *t)
{
    (void)t;
    battery_sample();
}

static void battery_hardware_init(void)
{
    if (s_battery_ctx.adc) return;
    adc_oneshot_unit_init_cfg_t unit_cfg = { .unit_id = BAT_ADC_UNIT };
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&unit_cfg, &s_battery_ctx.adc));

    adc_oneshot_chan_cfg_t chan_cfg = {
        .atten    = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_12,
    };
    ESP_ERROR_CHECK(adc_oneshot_config_channel(s_battery_ctx.adc, BAT_ADC_CHANNEL, &chan_cfg));

    adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id  = BAT_ADC_UNIT,
        .atten    = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_12,
    };
    ESP_ERROR_CHECK(adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_battery_ctx.cali));

    gpio_config_t io = {
        .intr_type    = GPIO_INTR_DISABLE,
        .mode         = GPIO_MODE_INPUT,
        .pin_bit_mask = BIT64(PIN_CHAG),
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&io));
}

bool battery_probe(void)
{
    battery_hardware_init();
    return battery_read();
}

void battery_init(void)
{
    if (s_battery_ctx.timer) return;
    battery_hardware_init();
    battery_sample();                       /* immediate — initialize the icon */
    s_battery_ctx.timer = lv_timer_create(battery_timer_cb, BAT_PERIOD_MS, NULL);
    lv_timer_set_repeat_count(s_battery_ctx.timer, -1);

    ESP_LOGI(TAG, "Initialized (10-s sampler, CHAG=GPIO%d, BT_M=ADC1_CH%d)",
             (int)NOMADCAST_BAT_CHG_PIN, (int)NOMADCAST_BAT_ADC_CHANNEL);
}

int  battery_get_percent(void) { return s_battery_ctx.last_percent; }
bool battery_is_charging(void) { return s_battery_ctx.last_charging; }
bool battery_is_critical(void) { return s_battery_ctx.sample_valid && s_battery_ctx.last_percent < 5; }
