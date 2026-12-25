#define _GNU_SOURCE
#include "sys_health.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/watchdog.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static void trim_trailing_ws(char* s) {
    if (!s) return;
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' ||
                       s[len - 1] == ' '  || s[len - 1] == '\t')) {
        s[--len] = '\0';
    }
}

static int read_thermal_temp_file(const char* path, float* out_c) {
    if (!path || !path[0] || !out_c) return -1;
    FILE* fp = fopen(path, "r");
    if (!fp) {
        fprintf(stderr, "[thermal] WARN: fopen(%s) failed: %s\n", path, strerror(errno));
        return -1;
    }
    int millic = 0;
    int rc = fscanf(fp, "%d", &millic);
    int saved_errno = errno;
    fclose(fp);
    if (rc != 1) {
        fprintf(stderr, "[thermal] WARN: failed to parse integer from %s (errno=%d)\n",
                path, saved_errno);
        return -1;
    }
    if (millic < THERMAL_MIN_MILLIC || millic > THERMAL_MAX_MILLIC) {
        fprintf(stderr, "[thermal] WARN: out-of-range reading %d mC from %s\n", millic, path);
        return -1;
    }
    *out_c = (float)millic / 1000.0f;
    return 0;
}

int thermal_monitor_init(ThermalMonitor* mon, const char* sysfs_root) {
    if (!mon) return -1;
    memset(mon, 0, sizeof(*mon));
    const char* root = (sysfs_root && sysfs_root[0]) ? sysfs_root : THERMAL_DEFAULT_ROOT;
    snprintf(mon->sysfs_root, sizeof(mon->sysfs_root), "%s", root);

    DIR* d = opendir(mon->sysfs_root);
    if (!d) {
        fprintf(stderr, "[thermal] ERROR: opendir(%s) failed: %s (no silent fallback)\n",
                mon->sysfs_root, strerror(errno));
        return -1;
    }

    struct dirent* ent;
    while ((ent = readdir(d)) != NULL) {
        if (strncmp(ent->d_name, "thermal_zone", 12) != 0) continue;
        mon->scanned_zones++;

        char type_path[THERMAL_FULL_PATH_MAX];
        int tn = snprintf(type_path, sizeof(type_path), "%s/%s/type", mon->sysfs_root, ent->d_name);
        if (tn < 0 || (size_t)tn >= sizeof(type_path)) continue;
        FILE* tf = fopen(type_path, "r");
        if (!tf) continue;

        char type_buf[128];
        type_buf[0] = '\0';
        if (fgets(type_buf, sizeof(type_buf), tf) != NULL) {
            trim_trailing_ws(type_buf);
        }
        fclose(tf);

        if (strcmp(type_buf, THERMAL_SOC_TYPE) == 0 && !mon->soc_matched) {
            snprintf(mon->soc_zone, sizeof(mon->soc_zone), "%.63s", ent->d_name);
            int pn = snprintf(mon->soc_temp_path, sizeof(mon->soc_temp_path), "%s/%s/temp",
                              mon->sysfs_root, ent->d_name);
            if (pn > 0 && (size_t)pn < sizeof(mon->soc_temp_path)) {
                mon->soc_matched = 1;
            }
        } else if (strcmp(type_buf, THERMAL_NPU_TYPE) == 0 && !mon->npu_matched) {
            snprintf(mon->npu_zone, sizeof(mon->npu_zone), "%.63s", ent->d_name);
            int pn = snprintf(mon->npu_temp_path, sizeof(mon->npu_temp_path), "%s/%s/temp",
                              mon->sysfs_root, ent->d_name);
            if (pn > 0 && (size_t)pn < sizeof(mon->npu_temp_path)) {
                mon->npu_matched = 1;
            }
        }
    }
    closedir(d);

    int matched = mon->soc_matched + mon->npu_matched;
    ThermalReading probe;
    thermal_monitor_read(mon, &probe);

    fprintf(stderr,
            "[thermal] root=%s scanned=%u matched=%d/2 | %s=%s(%.1fC,valid=%d) | %s=%s(%.1fC,valid=%d)\n",
            mon->sysfs_root, mon->scanned_zones, matched,
            THERMAL_SOC_TYPE, mon->soc_matched ? mon->soc_zone : "MISSING",
            probe.soc_temp_c, probe.soc_valid,
            THERMAL_NPU_TYPE, mon->npu_matched ? mon->npu_zone : "MISSING",
            probe.npu_temp_c, probe.npu_valid);
    if (!mon->soc_matched || !mon->npu_matched) {
        fprintf(stderr,
                "[thermal] WARN: incomplete thermal match (soc=%d npu=%d); missing zones marked valid=0\n",
                mon->soc_matched, mon->npu_matched);
    }
    return matched;
}

void thermal_monitor_read(const ThermalMonitor* mon, ThermalReading* out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!mon) return;

    if (mon->soc_matched) {
        float val = 0.0f;
        if (read_thermal_temp_file(mon->soc_temp_path, &val) == 0) {
            out->soc_temp_c = val;
            out->soc_valid = 1;
        }
    }
    if (mon->npu_matched) {
        float val = 0.0f;
        if (read_thermal_temp_file(mon->npu_temp_path, &val) == 0) {
            out->npu_temp_c = val;
            out->npu_valid = 1;
        }
    }
}

const char* wdt_mode_name(WdtMode mode) {
    switch (mode) {
        case WDT_MODE_DISABLED: return "DISABLED";
        case WDT_MODE_DRY_RUN:  return "DRY_RUN";
        case WDT_MODE_HARDWARE: return "HARDWARE";
        default:                return "UNKNOWN";
    }
}

int wdt_init(WdtController* wdt, const WdtConfig* cfg, uint64_t now_ns) {
    if (!wdt || !cfg) return -EINVAL;
    memset(wdt, 0, sizeof(*wdt));
    wdt->fd = -1;
    wdt->mode = cfg->requested_mode;
    wdt->requested_timeout_sec = cfg->timeout_sec ? cfg->timeout_sec : WDT_DEFAULT_TIMEOUT_SEC;
    wdt->feed_interval_ms = cfg->feed_interval_ms ? cfg->feed_interval_ms : WDT_DEFAULT_FEED_MS;
    snprintf(wdt->dev_path, sizeof(wdt->dev_path), "%s",
             (cfg->dev_path && cfg->dev_path[0]) ? cfg->dev_path : WDT_DEFAULT_DEV);

    if (cfg->requested_mode == WDT_MODE_DISABLED) {
        fprintf(stderr, "[wdt] mode=DISABLED (explicit --no-wdt)\n");
        return 0;
    }

    if (cfg->requested_mode == WDT_MODE_DRY_RUN) {
        wdt->actual_timeout_sec = wdt->requested_timeout_sec;
        snprintf(wdt->identity, sizeof(wdt->identity), "dry-run-stub");
        wdt->last_feed_ns = now_ns;
        fprintf(stderr, "[wdt] mode=DRY_RUN timeout=%us feed_interval=%ums (no hardware device opened)\n",
                wdt->actual_timeout_sec, wdt->feed_interval_ms);
        return 0;
    }

    /* WDT_MODE_HARDWARE: open real /dev/watchdog with O_CLOEXEC. */
    int fd = open(wdt->dev_path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        int err = errno;
        if (cfg->allow_fallback) {
            wdt->mode = WDT_MODE_DRY_RUN;
            wdt->actual_timeout_sec = wdt->requested_timeout_sec;
            snprintf(wdt->identity, sizeof(wdt->identity), "fallback-dry-run");
            wdt->last_feed_ns = now_ns;
            fprintf(stderr,
                    "[wdt] WARN: open(%s) failed (%s); explicit --wdt-allow-fallback -> mode=DRY_RUN (NOT hardware)\n",
                    wdt->dev_path, strerror(err));
            return 0;
        }
        fprintf(stderr,
                "[wdt] ERROR: open(%s) failed (%s); refusing silent downgrade (use --wdt-dry-run or --no-wdt for host)\n",
                wdt->dev_path, strerror(err));
        wdt->mode = WDT_MODE_DISABLED;
        return -err;
    }

    wdt->fd = fd;
    wdt->mode = WDT_MODE_HARDWARE;

    struct watchdog_info info;
    memset(&info, 0, sizeof(info));
    if (ioctl(fd, WDIOC_GETSUPPORT, &info) == 0) {
        snprintf(wdt->identity, sizeof(wdt->identity), "%.*s",
                 (int)(sizeof(info.identity)), (const char*)info.identity);
        wdt->options = info.options;
        wdt->supports_magic_close = ((info.options & WDIOF_MAGICCLOSE) != 0U) ? 1 : 0;
        wdt->supports_settimeout = ((info.options & WDIOF_SETTIMEOUT) != 0U) ? 1 : 0;
    } else {
        fprintf(stderr, "[wdt] WARN: ioctl(WDIOC_GETSUPPORT) failed on %s: %s\n",
                wdt->dev_path, strerror(errno));
        snprintf(wdt->identity, sizeof(wdt->identity), "unknown");
    }

    int req_t = (int)wdt->requested_timeout_sec;
    if (wdt->supports_settimeout) {
        if (ioctl(fd, WDIOC_SETTIMEOUT, &req_t) == 0 && req_t > 0) {
            wdt->actual_timeout_sec = (uint32_t)req_t;
        } else {
            fprintf(stderr, "[wdt] WARN: ioctl(WDIOC_SETTIMEOUT, %u) failed: %s\n",
                    wdt->requested_timeout_sec, strerror(errno));
        }
    }

    int cur_t = 0;
    if (ioctl(fd, WDIOC_GETTIMEOUT, &cur_t) == 0 && cur_t > 0) {
        wdt->actual_timeout_sec = (uint32_t)cur_t;
    }

    /* Perform initial keepalive immediately on open. */
    if (ioctl(fd, WDIOC_KEEPALIVE, 0) == 0) {
        wdt->feed_count = 1ULL;
        wdt->last_feed_ns = now_ns;
    } else {
        wdt->feed_err_count++;
        fprintf(stderr, "[wdt] WARN: initial WDIOC_KEEPALIVE failed on %s: %s\n",
                wdt->dev_path, strerror(errno));
    }

    double margin = (wdt->feed_interval_ms > 0U && wdt->actual_timeout_sec > 0U)
                        ? ((double)wdt->actual_timeout_sec * 1000.0 / (double)wdt->feed_interval_ms)
                        : 0.0;
    fprintf(stderr,
            "[wdt] mode=HARDWARE dev=%s fd=%d identity='%s' options=0x%x magic_close=%d "
            "req_timeout=%us actual_timeout=%us feed_interval=%ums margin=%.1fx\n",
            wdt->dev_path, wdt->fd, wdt->identity, wdt->options, wdt->supports_magic_close,
            wdt->requested_timeout_sec, wdt->actual_timeout_sec, wdt->feed_interval_ms, margin);
    return 0;
}

int wdt_feed(WdtController* wdt, uint64_t now_ns, int force) {
    if (!wdt || wdt->mode == WDT_MODE_DISABLED) return 0;

    if (wdt->paused) {
        wdt->paused_skip_count++;
        return 0;
    }

    uint64_t interval_ns = (uint64_t)wdt->feed_interval_ms * 1000000ULL;
    uint64_t elapsed_ns = (wdt->last_feed_ns > 0ULL && now_ns >= wdt->last_feed_ns)
                              ? (now_ns - wdt->last_feed_ns)
                              : interval_ns;
    if (!force && wdt->feed_count > 0ULL && elapsed_ns < interval_ns) {
        return 0;
    }

    if (wdt->mode == WDT_MODE_HARDWARE) {
        if (wdt->fd < 0) return -EBADF;
        if (ioctl(wdt->fd, WDIOC_KEEPALIVE, 0) != 0) {
            int err = errno;
            wdt->feed_err_count++;
            fprintf(stderr, "[wdt] ERROR: WDIOC_KEEPALIVE failed on %s (fd=%d): %s\n",
                    wdt->dev_path, wdt->fd, strerror(err));
            return -err;
        }
    }

    if (wdt->feed_count > 0ULL) {
        uint64_t gap_ms = elapsed_ns / 1000000ULL;
        if (gap_ms > wdt->max_feed_gap_ms) {
            wdt->max_feed_gap_ms = gap_ms;
        }
    }
    wdt->last_feed_ns = now_ns;
    wdt->feed_count++;
    return 1;
}

void wdt_pause(WdtController* wdt, const char* reason, uint64_t now_ns) {
    if (!wdt || wdt->mode == WDT_MODE_DISABLED) return;
    if (!wdt->paused) {
        wdt->paused = 1;
        wdt->paused_since_ns = now_ns;
        fprintf(stderr, "[wdt] FEED PAUSED (mode=%s reason=%s feeds=%lu)\n",
                wdt_mode_name(wdt->mode), reason ? reason : "unknown",
                (unsigned long)wdt->feed_count);
    }
}

int wdt_resume(WdtController* wdt, const char* reason, uint64_t now_ns) {
    if (!wdt || wdt->mode == WDT_MODE_DISABLED) return 0;
    if (wdt->paused) {
        uint64_t paused_ms = (now_ns >= wdt->paused_since_ns)
                                 ? ((now_ns - wdt->paused_since_ns) / 1000000ULL)
                                 : 0ULL;
        wdt->paused = 0;
        wdt->paused_since_ns = 0ULL;
        fprintf(stderr, "[wdt] FEED RESUMED (mode=%s reason=%s paused_ms=%lu)\n",
                wdt_mode_name(wdt->mode), reason ? reason : "unknown",
                (unsigned long)paused_ms);
        return wdt_feed(wdt, now_ns, 1);
    }
    return 0;
}

void wdt_close_safe(WdtController* wdt) {
    if (!wdt) return;
    if (wdt->mode == WDT_MODE_HARDWARE && wdt->fd >= 0) {
        const char magic = 'V';
        ssize_t wr = write(wdt->fd, &magic, 1);
        if (wr == 1) {
            wdt->magic_close_sent = 1;
            fprintf(stderr,
                    "[wdt] SAFE EXIT: sent magic close 'V' to %s (feeds=%lu errs=%lu max_gap=%lums)\n",
                    wdt->dev_path, (unsigned long)wdt->feed_count,
                    (unsigned long)wdt->feed_err_count, (unsigned long)wdt->max_feed_gap_ms);
        } else {
            fprintf(stderr,
                    "[wdt] ERROR: failed to write magic close 'V' to %s: %s\n",
                    wdt->dev_path, strerror(errno));
        }
        close(wdt->fd);
        wdt->fd = -1;
    } else if (wdt->mode == WDT_MODE_DRY_RUN) {
        fprintf(stderr,
                "[wdt] SAFE EXIT: mode=DRY_RUN (feeds=%lu paused_skips=%lu max_gap=%lums)\n",
                (unsigned long)wdt->feed_count, (unsigned long)wdt->paused_skip_count,
                (unsigned long)wdt->max_feed_gap_ms);
    }
    wdt->mode = WDT_MODE_DISABLED;
}
