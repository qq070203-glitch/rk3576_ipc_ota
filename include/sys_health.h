#ifndef RK3576_SYS_HEALTH_H_
#define RK3576_SYS_HEALTH_H_

#include <stddef.h>
#include <stdint.h>

#define THERMAL_DEFAULT_ROOT     "/sys/class/thermal"
#define THERMAL_SOC_TYPE         "soc-thermal"
#define THERMAL_NPU_TYPE         "npu-thermal"
#define THERMAL_PATH_MAX         256U
#define THERMAL_FULL_PATH_MAX    600U
#define THERMAL_ZONE_NAME_MAX    64U
#define THERMAL_MIN_MILLIC       (-40000)
#define THERMAL_MAX_MILLIC       (150000)

typedef struct ThermalMonitor {
    char     sysfs_root[THERMAL_PATH_MAX];
    char     soc_zone[THERMAL_ZONE_NAME_MAX];
    char     soc_temp_path[THERMAL_FULL_PATH_MAX];
    char     npu_zone[THERMAL_ZONE_NAME_MAX];
    char     npu_temp_path[THERMAL_FULL_PATH_MAX];
    uint32_t scanned_zones;
    int      soc_matched;
    int      npu_matched;
} ThermalMonitor;

typedef struct ThermalReading {
    float soc_temp_c;
    float npu_temp_c;
    int   soc_valid;
    int   npu_valid;
} ThermalReading;

/* Scan <sysfs_root>/thermal_zone* and match by exact `type` string:
 * "soc-thermal" and "npu-thermal". Never silently fabricates readings.
 * Returns number of matched target zones (0..2), or -1 on invalid args / opendir failure. */
int thermal_monitor_init(ThermalMonitor* mon, const char* sysfs_root);

/* Read current temperatures from matched sysfs `temp` paths.
 * Sets soc_valid / npu_valid to 1 only when read succeeds and value is in valid range. */
void thermal_monitor_read(const ThermalMonitor* mon, ThermalReading* out);

/* =========================================================================
 * Hardware Watchdog Controller (/dev/watchdog)
 * ========================================================================= */

#define WDT_DEFAULT_DEV          "/dev/watchdog"
#define WDT_DEFAULT_TIMEOUT_SEC  15U
#define WDT_DEFAULT_FEED_MS      1000U

typedef enum WdtMode {
    WDT_MODE_DISABLED = 0,
    WDT_MODE_DRY_RUN  = 1,
    WDT_MODE_HARDWARE = 2
} WdtMode;

typedef struct WdtConfig {
    const char* dev_path;        /* default "/dev/watchdog" */
    WdtMode     requested_mode;  /* HARDWARE, DRY_RUN, or DISABLED */
    int         allow_fallback;  /* explicit opt-in: downgrade HARDWARE open error to DRY_RUN */
    uint32_t    timeout_sec;     /* requested WDT timeout in seconds (default 15s) */
    uint32_t    feed_interval_ms;/* keepalive interval in ms (default 1000ms) */
} WdtConfig;

typedef struct WdtController {
    WdtMode  mode;
    int      fd;
    char     dev_path[128];
    char     identity[64];
    uint32_t options;
    int      supports_magic_close;
    int      supports_settimeout;
    uint32_t requested_timeout_sec;
    uint32_t actual_timeout_sec;
    uint32_t feed_interval_ms;
    int      paused;
    uint64_t paused_since_ns;
    uint64_t last_feed_ns;
    uint64_t feed_count;
    uint64_t feed_err_count;
    uint64_t paused_skip_count;
    uint64_t max_feed_gap_ms;
    int      magic_close_sent;
} WdtController;

const char* wdt_mode_name(WdtMode mode);

/* Initialize watchdog controller.
 * In WDT_MODE_HARDWARE, open() failure returns -errno unless allow_fallback != 0
 * (no silent downgrade). */
int wdt_init(WdtController* wdt, const WdtConfig* cfg, uint64_t now_ns);

/* Feed watchdog if feed_interval_ms has elapsed (or force != 0).
 * Returns 1 if fed, 0 if skipped (interval not reached, disabled, or paused), <0 on ioctl error. */
int wdt_feed(WdtController* wdt, uint64_t now_ns, int force);

/* Pause feeding (e.g. during business hang interception). */
void wdt_pause(WdtController* wdt, const char* reason, uint64_t now_ns);

/* Resume feeding after recovery and immediately perform a keepalive feed. */
int wdt_resume(WdtController* wdt, const char* reason, uint64_t now_ns);

/* Safe exit: send magic close 'V' before close() in hardware mode. */
void wdt_close_safe(WdtController* wdt);

#endif /* RK3576_SYS_HEALTH_H_ */
