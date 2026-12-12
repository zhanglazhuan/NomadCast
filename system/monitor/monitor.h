#ifndef MONITOR_H
#define MONITOR_H

#ifdef __cplusplus
extern "C" {
#endif

/* ── Sampling / alert threshold configuration ───────────────────────────── */
#define MONITOR_SAMPLE_INTERVAL_SEC        60        /* sampling interval (s) */
#define MONITOR_DRAM_USED_PCT_THRESHOLD    80        /* internal DRAM usage alert threshold (%) */
#define MONITOR_PSRAM_USED_PCT_THRESHOLD   80        /* PSRAM usage alert threshold (%) */
#define MONITOR_DRAM_MIN_FREE_THRESHOLD    (32*1024) /* internal DRAM free alert threshold (bytes) */
#define MONITOR_ALERT_DURATION_SEC         30        /* stay over threshold this long before alerting (s) */

/** Start runtime monitoring: print metrics every MONITOR_SAMPLE_INTERVAL_SEC and raise threshold alerts. */
void monitor_init(void);

/** Print metrics once and check thresholds immediately (callable manually). */
void monitor_report(void);

#ifdef __cplusplus
}
#endif

#endif
